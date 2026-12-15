/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license.                                          *
 * See backends/metal/licenses/XeniOS-LICENSE for the full terms.             *
 ******************************************************************************
 */

#ifndef XENIA_UI_METAL_METAL_PRESENTER_H_
#define XENIA_UI_METAL_METAL_PRESENTER_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <vector>

#include "rex/ui/metal/metal_provider.h"
#include "rex/ui/presenter.h"
#include "rex/ui/surface.h"

#ifdef __OBJC__
@class CAMetalLayer;
@protocol MTLCommandQueue;
@protocol MTLTexture;
#else
typedef struct objc_object CAMetalLayer;
typedef struct objc_object* id;
#endif

namespace rex {
namespace gpu::v10 {
namespace metal {

class MetalProvider;
class MetalSpatialScaler;

// Resolves CAMetalLayer.maximumDrawableCount for the current platform and cvar value.
// - macOS defaults to 2 drawables (lower WindowServer latency with vsync phase lock) unless
//   metal_present_drawables is 3 or 0.
// - iOS defaults to 3 drawables (triple buffering) because vsync phase lock is disabled and
//   ProMotion dynamically adjusts scanout intervals (10-120 Hz); with 2 drawables nextDrawable
//   stalls the GPU Commands thread for 27-50 ms waiting on display retirement. An explicit
//   REX_METAL_PRESENT_DRAWABLES override is still honored for A/B testing.
inline uint32_t ResolvePresentDrawableCount(int32_t cvar_value, bool is_ios,
                                            bool explicit_override) {
  if (cvar_value == 3 || cvar_value == 0) {
    return 3;
  }
  if (is_ios && !explicit_override) {
    return 3;
  }
  return 2;
}

// Frame id handed to frame_interp::Process. Uses the frame logger's id when available (preserving
// skipped-frame detection), and falls back to the presenter's monotonic refresh sequence when
// frame logging is disabled (default on iOS) so 2x frame generation still runs.
inline uint64_t ResolveFrameInterpId(uint64_t frame_log_id, uint64_t fallback_seq) {
  return frame_log_id ? frame_log_id : fallback_seq;
}

// Self-protecting adaptive frame pacer for iOS ProMotion displays (60/120 Hz).
// Detects steady sub-refresh guest cadences (e.g. 15, 20, 24, 30, 40, 60 FPS on 120 Hz — including
// alternating 3-5-3-5 judder such as 25 ms / 41.7 ms) and computes the Apple-recommended
// afterMinimumDuration = (k - 0.5) * refresh_period for MTLCommandBuffer
// presentDrawable:afterMinimumDuration:. Automatically disengages on unlocked/variable framerates,
// framerate speedups (e.g. 30 -> 60 FPS menu transitions), or any nextDrawable backpressure (> 4 ms).
class ProMotionFramePacer {
 public:
  static constexpr double kMinRefreshHz = 20.0;
  static constexpr double kMaxRefreshHz = 500.0;
  static constexpr double kMaxPacedIntervalSeconds = 0.072;  // down to 15 FPS (66.7 ms)
  static constexpr double kDrawableBackoffThresholdSeconds = 0.004;
  static constexpr int kBackoffCooldownFrames = 12;
  static constexpr size_t kWindowSize = 8;

  void Reset() {
    last_frame_time_s_ = 0.0;
    last_pair_time_s_ = 0.0;
    sample_count_ = 0;
    sample_index_ = 0;
    locked_refreshes_ = 0;
    fast_streak_ = 0;
    backoff_cooldown_ = 0;
  }

  void SetDisplayRefreshHz(double hz) {
    if (!(hz >= kMinRefreshHz && hz <= kMaxRefreshHz)) hz = 60.0;
    if (std::fabs(hz - refresh_hz_) > 0.5) {
      refresh_hz_ = hz;
      Reset();
    }
  }

  double DisplayRefreshHz() const { return refresh_hz_; }
  int LockedRefreshes() const { return locked_refreshes_; }

  static double MinDurationForRefreshes(int refreshes, double period) {
    if (refreshes < 2 || period <= 0.0) return 0.0;
    return (double(refreshes) - 0.5) * period;
  }

  double OnNewGuestFrame(double now_s, double drawable_wait_s, bool vsync_enabled) {
    if (!vsync_enabled || now_s <= 0.0) {
      Reset();
      return 0.0;
    }

    const double period = 1.0 / refresh_hz_;

    if (drawable_wait_s > kDrawableBackoffThresholdSeconds) {
      locked_refreshes_ = 0;
      fast_streak_ = 0;
      backoff_cooldown_ = kBackoffCooldownFrames;
    }

    double dt = 0.0;
    if (last_frame_time_s_ > 0.0 && now_s > last_frame_time_s_) {
      dt = now_s - last_frame_time_s_;
    }

    // Pair-averaged interval smooths alternating uneven frames (e.g. 25 ms / 41.7 ms at 30 FPS)
    // directly to their true 33.3 ms cadence.
    double cadence_sample = dt;
    if (last_pair_time_s_ > 0.0 && now_s > last_pair_time_s_) {
      const double pair_avg = 0.5 * (now_s - last_pair_time_s_);
      if (dt > 0.0 && dt < 0.15 && pair_avg < 0.15) {
        cadence_sample = pair_avg;
      }
    }

    last_pair_time_s_ = last_frame_time_s_;
    last_frame_time_s_ = now_s;

    if (dt <= 0.0 || dt >= 0.2) {
      locked_refreshes_ = 0;
      fast_streak_ = 0;
      return 0.0;
    }

    if (backoff_cooldown_ > 0) {
      --backoff_cooldown_;
      RecordSample(cadence_sample);
      return 0.0;
    }

    if (locked_refreshes_ >= 2) {
      const double fast_threshold = (double(locked_refreshes_) - 0.75) * period;
      if (dt < fast_threshold) {
        if (++fast_streak_ >= 3) {
          locked_refreshes_ = 0;
          fast_streak_ = 0;
          sample_count_ = 0;
          sample_index_ = 0;
          RecordSample(dt);
          return 0.0;
        }
      } else {
        fast_streak_ = 0;
      }
    }

    RecordSample(cadence_sample);

    if (sample_count_ < kWindowSize) {
      return locked_refreshes_ >= 2 ? MinDurationForRefreshes(locked_refreshes_, period) : 0.0;
    }

    double sorted[kWindowSize];
    for (size_t i = 0; i < kWindowSize; ++i) sorted[i] = samples_[i];
    std::sort(sorted, sorted + kWindowSize);
    const double median = 0.5 * (sorted[kWindowSize / 2 - 1] + sorted[kWindowSize / 2]);
    const double iqr = sorted[kWindowSize * 3 / 4] - sorted[kWindowSize / 4];

    if (median > kMaxPacedIntervalSeconds || median < 1.5 * period) {
      locked_refreshes_ = 0;
      return 0.0;
    }

    // Conservative integer refresh snap: avoids throttling a slightly faster producer (e.g. 32 FPS)
    // down to a slower refresh multiple (30 FPS).
    const int k = int(std::floor(median / period + 0.15));
    const int max_k = std::max(2, int(std::floor(kMaxPacedIntervalSeconds / period)));
    if (k < 2 || k > max_k) {
      locked_refreshes_ = 0;
      return 0.0;
    }

    const double target_interval = double(k) * period;
    const double rel_err = std::fabs(median - target_interval) / target_interval;
    const double max_iqr = std::max(0.5 * period, 0.12 * target_interval);
    if (rel_err <= 0.12 && iqr <= max_iqr) {
      locked_refreshes_ = k;
      return MinDurationForRefreshes(k, period);
    }

    locked_refreshes_ = 0;
    return 0.0;
  }

 private:
  void RecordSample(double sample_s) {
    samples_[sample_index_] = sample_s;
    sample_index_ = (sample_index_ + 1) % kWindowSize;
    if (sample_count_ < kWindowSize) ++sample_count_;
  }

  double refresh_hz_ = 60.0;
  double last_frame_time_s_ = 0.0;
  double last_pair_time_s_ = 0.0;
  double samples_[kWindowSize] = {};
  size_t sample_count_ = 0;
  size_t sample_index_ = 0;
  int locked_refreshes_ = 0;
  int fast_streak_ = 0;
  int backoff_cooldown_ = 0;
};

class MetalGuestOutputRefreshContext final
    : public Presenter::GuestOutputRefreshContext {
 public:
  MetalGuestOutputRefreshContext(bool& is_8bpc_out_ref, id resource)
      : Presenter::GuestOutputRefreshContext(is_8bpc_out_ref),
        resource_(resource) {}

  // The guest output Metal texture that the refresher should write to.
  // Initial state is undefined, refresher must write all pixels.
  id resource_uav_capable() const { return resource_; }
  void SetSubmissionId(uint64_t submission_id) {
    submission_id_ = submission_id;
  }
  uint64_t submission_id() const { return submission_id_; }

 private:
  id resource_;
  uint64_t submission_id_ = 0;
};

class MetalUIDrawContext final : public UIDrawContext {
 public:
  MetalUIDrawContext(Presenter& presenter, uint32_t render_target_width,
                     uint32_t render_target_height,
                     id command_buffer,  // id<MTLCommandBuffer>
                     id render_encoder)  // id<MTLRenderCommandEncoder>
      : UIDrawContext(&presenter, render_target_width, render_target_height),
        command_buffer_(command_buffer),
        render_encoder_(render_encoder) {}

  id command_buffer() const { return command_buffer_; }  // id<MTLCommandBuffer>
  id render_encoder() const {
    return render_encoder_;
  }  // id<MTLRenderCommandEncoder>

 private:
  id command_buffer_;  // id<MTLCommandBuffer>
  id render_encoder_;  // id<MTLRenderCommandEncoder>
};

class MetalPresenter : public Presenter {
 public:
  MetalPresenter(MetalProvider* provider,
                 HostGPULossCallback host_gpu_loss_callback,
                 const PresenterDriver& driver);
  ~MetalPresenter() override;

  bool Initialize();
  void Shutdown();

  Surface::TypeFlags GetSupportedSurfaceTypes() const override;
  bool PrefersGuestOutputThreadPaint() const override { return true; }
  struct CaptureTiming {
    int64_t frame_submitted_monotonic_us = 0;
    uint64_t frame_id = 0;
    uint64_t submission_id = 0;
  };
  bool CaptureGuestOutput(RawImage& image_out);
  bool CaptureGuestOutput(RawImage& image_out, CaptureTiming* timing);
  // Captures only while `presenter` is still the live one; holds the destructor off meanwhile.
  static bool CaptureIfLive(MetalPresenter* presenter, RawImage& image_out, CaptureTiming* timing);
  // Test control `capture screen`: the presented drawable after the ImGui overlay (turbo notice,
  // F3 overlay, menus), RGBA8 at window pixel size. Only while a request is pending does the
  // layer switch to framebufferOnly = NO (restored right after), so it costs nothing otherwise.
  // Call from a non-UI thread; waits for the next paint.
  bool CaptureScreen(RawImage& image_out, uint32_t timeout_ms, uint64_t* frame_id_out);
  // Captures screen only while `presenter` is still the live one; holds teardown off meanwhile.
  static bool CaptureScreenIfLive(MetalPresenter* presenter, RawImage& image_out, uint32_t timeout_ms,
                                  uint64_t* frame_id_out);
  void CloseScreenCaptures();
  // Test control `capture at <frame> ...` (frame-matched parity, docs/readiness.md): the guest output of
  // exactly these guest frames, read back on the GPU thread as each frame's output is refreshed, so
  // arms of an A/B capture the same guest moments. Returns 1 when all were captured, 0 on timeout,
  // -1 when the first frame had already passed, another request is pending or a readback failed
  // (captures_out holds what was captured; *current_frame_out = the last frame seen). Call from a
  // non-UI, non-GPU thread.
  struct FrameCapture {
    RawImage image;
    CaptureTiming timing;
    uint64_t requested_frame = 0;
    uint32_t pixel_format = 0;
    bool ok = false;
  };
  int CaptureGuestOutputAtFrames(const std::vector<uint64_t>& target_frames, uint32_t timeout_ms,
                                 std::vector<FrameCapture>& captures_out, uint64_t* current_frame_out);
  // Ends a pending CaptureGuestOutputAtFrames early (the caller gets what was captured so far), refuses new
  // ones and returns once no caller is inside it any more. Called before the presenter goes away.
  void CloseFrameCaptures();

  bool CopyTextureToGuestOutput(MTL::Texture* source_texture, id dest_texture,
                                uint32_t source_width, uint32_t source_height,
                                bool force_swap_rb, bool use_pwl_gamma_ramp,
                                uint64_t* submission_out = nullptr);

  bool UpdateGammaRamp(const void* table_data, size_t table_bytes,
                       const void* pwl_data, size_t pwl_bytes);

 protected:
  PaintResult DriverPaintAndPresent(bool execute_ui_drawers) override;

  SurfacePaintConnectResult ConnectOrReconnectPaintingToSurfaceFromUIThread(
      Surface& new_surface, uint32_t new_surface_width,
      uint32_t new_surface_height, bool was_paintable,
      bool& is_vsync_implicit_out) override;
  void DriverDisconnectPaintingFromSurface() override;
  bool DriverRefreshGuestOutput(
      uint32_t mailbox_index, uint32_t frontbuffer_width,
      uint32_t frontbuffer_height,
      rex::MoveOnlyFunction<bool(GuestOutputRefreshContext& context)> refresher,
      bool& is_8bpc_out_ref) override;

 private:
  // Metal's blit encoder copyFromTexture:toTexture requires identical pixel
  // formats. The swap surface may be 10-bit or BGRA while the guest output is
  // RGBA8 for PNG capture, so a shader conversion path is required.
  bool EnsureCopyTextureConvertPipelines();
  // RGBA8 with alpha 255 from a guest output readback (RGBA8, BGRA8 or 10-bit packed).
  static void ConvertGuestOutputReadbackToRGBA8(RawImage& image_out, uint32_t pixel_format);
  void MaybeReadBackGuestOutputForFrameCapture(uint32_t mailbox_index);
  bool EnsureApplyGammaPipelines();
  bool EnsureGuestOutputPaintResources(uint32_t pixel_format);

  struct PresenterTextureViewCacheEntry {
    MTL::Texture* parent = nullptr;
    MTL::Texture* view = nullptr;
    bool full_descriptor = false;
    MTL::PixelFormat pixel_format = MTL::PixelFormatInvalid;
    MTL::TextureType texture_type = MTL::TextureType2D;
    uint64_t level_location = 0;
    uint64_t level_length = 0;
    uint64_t slice_location = 0;
    uint64_t slice_length = 0;
    MTL::TextureSwizzleChannels swizzle = {};
  };

  MTL::Texture* GetCachedPresenterPixelFormatView(
      PresenterTextureViewCacheEntry& entry, MTL::Texture* parent,
      MTL::PixelFormat pixel_format);
  MTL::Texture* GetCachedPresenterTextureView(
      PresenterTextureViewCacheEntry& entry, MTL::Texture* parent,
      MTL::PixelFormat pixel_format, MTL::TextureType texture_type,
      NS::Range level_range, NS::Range slice_range,
      MTL::TextureSwizzleChannels swizzle);
  void ReleaseCachedPresenterTextureView(PresenterTextureViewCacheEntry& entry);
  void ReleaseCachedPresenterTextureViews();

  MetalProvider* provider_;
  MTL::Device* device_ = nullptr;

  CAMetalLayer* metal_layer_ = nullptr;
  struct ScreenCaptureRequest;
  struct FrameCaptureRequest;
  std::shared_ptr<FrameCaptureRequest> frame_capture_;  // guarded by frame_capture_mutex_
  std::mutex frame_capture_mutex_;
  std::atomic<bool> frame_capture_pending_{false};
  bool frame_capture_closed_ = false;           // guarded by frame_capture_mutex_
  int frame_capture_callers_ = 0;               // guarded by frame_capture_mutex_
  std::condition_variable frame_capture_idle_;  // frame_capture_callers_ reached 0
  std::atomic<uint64_t> last_refreshed_frame_{0};
  std::shared_ptr<ScreenCaptureRequest> screen_capture_;  // guarded by screen_capture_mutex_
  std::mutex screen_capture_mutex_;
  std::atomic<bool> screen_capture_pending_{false};
  bool screen_capture_closed_ = false;           // guarded by screen_capture_mutex_
  int screen_capture_callers_ = 0;               // guarded by screen_capture_mutex_
  std::condition_variable screen_capture_idle_;  // screen_capture_callers_ reached 0
  bool screen_capture_restore_fbo_ = false;  // UI thread
  bool WaitForScreenCapture(std::shared_ptr<ScreenCaptureRequest> request, RawImage& image_out, uint32_t timeout_ms,
                            uint64_t* frame_id_out);
  id command_queue_ = nullptr;  // id<MTLCommandQueue>
  id shared_event_ = nullptr;   // id<MTLSharedEvent>

  // Compute pipeline state used to convert/copy from swap formats to the
  // RGBA8 guest output texture.
  id copy_texture_convert_pipeline_2d_ =
      nullptr;  // id<MTLComputePipelineState>
  id copy_texture_convert_pipeline_2d_array_ =
      nullptr;                               // id<MTLComputePipelineState>
  id apply_gamma_table_pipeline_ = nullptr;  // id<MTLComputePipelineState>
  id apply_gamma_pwl_pipeline_ = nullptr;    // id<MTLComputePipelineState>
  id gamma_output_texture_ = nullptr;        // id<MTLTexture>
  uint32_t gamma_output_width_ = 0;
  uint32_t gamma_output_height_ = 0;
  id gamma_ramp_buffer_ = nullptr;         // id<MTLBuffer>
  id gamma_ramp_table_texture_ = nullptr;  // id<MTLTexture>
  id gamma_ramp_pwl_texture_ = nullptr;    // id<MTLTexture>
  uint32_t gamma_ramp_buffer_size_ = 0;
  bool gamma_ramp_table_valid_ = false;
  bool gamma_ramp_pwl_valid_ = false;
  PresenterTextureViewCacheEntry linear_presenter_view_;
  PresenterTextureViewCacheEntry array_presenter_view_;
  PresenterTextureViewCacheEntry swizzle_presenter_view_;
  id guest_output_pipeline_bilinear_ = nullptr;  // id<MTLRenderPipelineState>
  id guest_output_pipeline_bilinear_dither_ =
      nullptr;                         // id<MTLRenderPipelineState>
  id guest_output_sampler_ = nullptr;  // id<MTLSamplerState>
  uint32_t guest_output_pipeline_format_ = 0;

  // MetalFX spatial upscaling (metal_upscale_mode); made on first use, never when off.
  std::unique_ptr<MetalSpatialScaler> spatial_scaler_;
  uint64_t fi_last_frame_id_ = 0;  // [frame-interp] last guest frame handed to frame_interp::Process (UI thread)
  bool fi_layer_on_ = false;       // [frame-interp] the last paint went through the present thread (UI thread)
  float surface_scale_ = 1.0f;
  // CAMetalLayer contentsScale: the window's backing scale (REX_METAL_RETINA, default on) or 1.
  float layer_contents_scale_ = 1.0f;
  // Despite the name these are the surface size from the SDK, which on macOS is already in
  // pixels (SDL_GetWindowSizeInPixels); surface_scale_ stays 1 there.
  uint32_t surface_width_in_points_ = 0;
  uint32_t surface_height_in_points_ = 0;

  // Guest output textures for PNG capture (mailbox system)
  std::array<id, kGuestOutputMailboxSize> guest_output_textures_;
  std::atomic<uint32_t> last_guest_output_mailbox_index_{UINT32_MAX};
  std::array<uint64_t, kGuestOutputMailboxSize> guest_output_submissions_{};
  uint64_t VsyncLockFrameId(uint32_t mailbox_index) const;
  std::array<uint64_t, kGuestOutputMailboxSize> guest_output_frame_ids_{};
  std::array<uint64_t, kGuestOutputMailboxSize> guest_output_interp_ids_{};
  uint64_t guest_output_interp_seq_ = 0;
  std::array<int64_t, kGuestOutputMailboxSize> guest_output_submitted_us_{};
  std::atomic<uint64_t> guest_output_submission_counter_{0};
  uint64_t last_paced_submission_ = 0;
  ProMotionFramePacer promotion_pacer_;
};

}  // namespace metal
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_UI_METAL_METAL_PRESENTER_H_
