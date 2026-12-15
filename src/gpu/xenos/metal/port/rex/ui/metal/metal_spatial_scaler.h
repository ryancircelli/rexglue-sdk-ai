// SPDX-License-Identifier: BSD-3-Clause
// metal_spatial_scaler.h - MetalFX spatial upscaling (MTLFXSpatialScaler) of the guest output before the present
// pass draws it into the drawable.
//
// With frame generation on, the presenter interpolates first (at the guest resolution) and upscales each presented
// frame, real or generated: motion estimation scales with the pixel count, so interpolating at 1280x720 costs about
// a quarter of interpolating at 2560x1440, while the spatial scaler runs once per presented frame in either order.
// Both read the previous stage's texture directly (no copies).
//
// Not thread-safe; manual reference counting (like the presenter).
#pragma once

#import <Metal/Metal.h>

#include <atomic>
#include <cstdint>
#include <memory>

namespace rex::gpu::v10::metal {

class MetalSpatialScaler {
 public:
  // MTLFXSpatialScaler is available (macOS 13 / iOS 16) and supports this device.
  static bool Supported(id<MTLDevice> device);

  // Receives the scaler's "[upscale] ..." lines (warn: creation failed). The driver's logging lives outside this
  // file so the scaler builds on its own in tests.
  using LogFn = void (*)(bool warn, const char* message);

  explicit MetalSpatialScaler(id<MTLDevice> device, LogFn log = nullptr);
  ~MetalSpatialScaler();
  MetalSpatialScaler(const MetalSpatialScaler&) = delete;
  MetalSpatialScaler& operator=(const MetalSpatialScaler&) = delete;

  // Encodes the top-left in_width x in_height of `input` upscaled to out_width x out_height (at least the input on
  // both axes, larger on one). Perceptual colour processing unless `linear`. Returns the output texture (private,
  // owned by the scaler, valid until the next Encode or Release), or nil when nothing was encoded: unsupported, not
  // an upscale, or creation failed; the caller then draws `input` bilinear. The scaler and output are recreated
  // only when a size, the pixel format or the colour mode changes.
  id<MTLTexture> Encode(id<MTLCommandBuffer> command_buffer, id<MTLTexture> input, uint32_t in_width,
                        uint32_t in_height, uint32_t out_width, uint32_t out_height, bool linear = false);

  // Frees the scaler and output (surface disconnect, shutdown); the next Encode recreates them.
  void Release();

  uint64_t frames() const { return stats_->frames.load(std::memory_order_relaxed); }
  // Mean GPU time of the command buffers that carried an upscale (completed ones only).
  double MeanGpuMs() const;
  // "[upscale] totals: ..." to the log function, if anything was upscaled.
  void LogTotals() const;

 private:
  void Log(bool warn, const char* format, ...) const __attribute__((format(printf, 3, 4)));

  struct Stats {
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> gpu_samples{0};
    std::atomic<uint64_t> gpu_ns{0};
  };

  id<MTLDevice> device_;
  LogFn log_;
  bool supported_;
  id scaler_ = nil;  // id<MTLFXSpatialScaler>
  id<MTLTexture> output_ = nil;
  uint32_t in_width_ = 0, in_height_ = 0, out_width_ = 0, out_height_ = 0;
  MTLPixelFormat format_ = MTLPixelFormatInvalid;
  bool linear_ = false;
  bool failed_ = false;  // creation failed for the current key: bilinear until it changes
  // Shared with completion handlers, which may run after the scaler is gone.
  std::shared_ptr<Stats> stats_ = std::make_shared<Stats>();
};

}  // namespace rex::gpu::v10::metal
