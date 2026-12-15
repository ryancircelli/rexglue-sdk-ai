// SPDX-License-Identifier: BSD-3-Clause
// Frame generation's present thread across an iOS background: it commits nothing while the host is backgrounded,
// picks up again on resume, and stops without a deadlock while still backgrounded. The lifecycle flag is the real
// librexbase one; the layer has no window.

#include "rex/ui/metal/metal_frame_interp.h"
#include "rex/ui/metal/metal_presenter.h"

#include <rex/ui/ios_host_surface_c.h>

#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>

// The present thread reports to the vsync lock and the frame log, which this test does not run.
namespace rex::gpu::v10::metal::vsync_lock {
bool DisplayGrid(double*, double*) { return false; }
void OnPresented(uint64_t, double) {}
void OnExternalSchedule(uint64_t, double, double, bool) {}
}  // namespace rex::gpu::v10::metal::vsync_lock
namespace rex::gpu::v10::metal::frame_log {
bool Enabled() { return false; }
void Presented(uint64_t, double) {}
}  // namespace rex::gpu::v10::metal::frame_log

namespace {

namespace fi = rex::gpu::v10::metal::frame_interp;

// Seconds Drain took: short when the present thread handled every queued job, the timeout when it is holding one.
double DrainSeconds(double timeout_s) {
  const auto start = std::chrono::steady_clock::now();
  fi::Drain(timeout_s);
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

TEST_CASE("frame generation present thread pauses in the background, resumes and stops cleanly",
          "[gpu][ios][frame-gen]") {
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  if (!device) {
    SKIP("no Metal device");
  }
  id<MTLCommandQueue> queue = [device newCommandQueue];
  CAMetalLayer* layer = [CAMetalLayer layer];
  layer.device = device;
  layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  layer.drawableSize = CGSizeMake(64, 64);
  auto submit = [&] {
    void* target = fi::AcquireTarget((__bridge void*)device, 64, 64);
    REQUIRE(target);
    fi::SubmitPresent((__bridge void*)layer, (__bridge void*)queue, target, false, 0, 0, 0);
  };
  rex_ios_set_backgrounded(false);

  // Foreground: the job is handled at once (presented, or skipped if a windowless layer vends no drawable).
  submit();
  CHECK(DrainSeconds(3.0) < 1.5);

  // Backgrounded: the present thread holds the job and commits nothing until resume.
  rex_ios_set_backgrounded(true);
  submit();
  CHECK(DrainSeconds(0.3) >= 0.25);
  rex_ios_set_backgrounded(false);
  CHECK(DrainSeconds(3.0) < 1.0);  // the stale job is dropped without a present

  // Stopping (game switch, quit, frame generation off) while backgrounded with a job held must not deadlock.
  rex_ios_set_backgrounded(true);
  submit();
  DrainSeconds(0.1);
  auto stopped = std::async(std::launch::async, [] { fi::StopPresentThread(); });
  const bool stopped_in_time = stopped.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  rex_ios_set_backgrounded(false);  // lets the future's destructor return if the stop did hang
  CHECK(stopped_in_time);

  // The next present starts a new thread that works normally.
  submit();
  CHECK(DrainSeconds(3.0) < 1.5);
  fi::StopPresentThread();
  fi::ReleaseResources();
  [queue release];
  [device release];
}

TEST_CASE("present drawable count defaults to triple buffering on iOS and preserves macOS defaults",
          "[gpu][ios][present]") {
  using rex::gpu::v10::metal::ResolvePresentDrawableCount;
  // macOS: default cvar=2 stays 2 for vsync-lock low latency; 3 and 0 select 3.
  CHECK(ResolvePresentDrawableCount(2, /*is_ios=*/false, /*explicit_override=*/false) == 2);
  CHECK(ResolvePresentDrawableCount(3, /*is_ios=*/false, /*explicit_override=*/false) == 3);
  CHECK(ResolvePresentDrawableCount(0, /*is_ios=*/false, /*explicit_override=*/false) == 3);

  // iOS: default cvar=2 promotes to 3 (triple-buffered) to avoid 27-50 ms ProMotion nextDrawable stalls.
  CHECK(ResolvePresentDrawableCount(2, /*is_ios=*/true, /*explicit_override=*/false) == 3);
  CHECK(ResolvePresentDrawableCount(3, /*is_ios=*/true, /*explicit_override=*/false) == 3);
  CHECK(ResolvePresentDrawableCount(0, /*is_ios=*/true, /*explicit_override=*/false) == 3);
  // Explicit REX_METAL_PRESENT_DRAWABLES=2 override is still honored on iOS for A/B testing.
  CHECK(ResolvePresentDrawableCount(2, /*is_ios=*/true, /*explicit_override=*/true) == 2);
}

TEST_CASE("frame interpolation id falls back to monotonic sequence when frame logging is disabled",
          "[gpu][ios][frame-gen]") {
  using rex::gpu::v10::metal::ResolveFrameInterpId;
  CHECK(ResolveFrameInterpId(42, 7) == 42);
  CHECK(ResolveFrameInterpId(0, 7) == 7);
  CHECK(ResolveFrameInterpId(0, 8) == 8);
}

TEST_CASE("ProMotion frame pacer smooths 15/20/30/60 FPS cadences and protects against stalls",
          "[gpu][ios][present]") {
  using Catch::Approx;
  using rex::gpu::v10::metal::ProMotionFramePacer;

  constexpr double kHz120 = 120.0;
  constexpr double kPeriod120 = 1.0 / kHz120;

  SECTION("steady 30 FPS on 120 Hz ProMotion locks to 4 refreshes") {
    ProMotionFramePacer pacer;
    pacer.SetDisplayRefreshHz(kHz120);
    double t = 10.0;
    double dur = 0.0;
    for (int i = 0; i < 12; ++i) {
      dur = pacer.OnNewGuestFrame(t, 0.0002, true);
      t += 1.0 / 30.0;
    }
    CHECK(pacer.LockedRefreshes() == 4);
    CHECK(dur == Approx(3.5 * kPeriod120).margin(1e-6));
  }

  SECTION("uneven alternating 25 ms / 41.7 ms 30 FPS cadence smooths cleanly to 4 refreshes") {
    ProMotionFramePacer pacer;
    pacer.SetDisplayRefreshHz(kHz120);
    double t = 10.0;
    double dur = 0.0;
    for (int i = 0; i < 20; ++i) {
      dur = pacer.OnNewGuestFrame(t, 0.0002, true);
      t += (i % 2 == 0) ? (3.0 * kPeriod120) : (5.0 * kPeriod120);
    }
    CHECK(pacer.LockedRefreshes() == 4);
    CHECK(dur == Approx(3.5 * kPeriod120).margin(1e-6));
  }

  SECTION("steady 15, 20, and 60 FPS on 120 Hz ProMotion select 8, 6, and 2 refreshes") {
    struct Case {
      double fps;
      int expected_k;
    } cases[] = {{15.0, 8}, {20.0, 6}, {60.0, 2}};
    for (const auto& c : cases) {
      ProMotionFramePacer pacer;
      pacer.SetDisplayRefreshHz(kHz120);
      double t = 10.0;
      double dur = 0.0;
      for (int i = 0; i < 12; ++i) {
        dur = pacer.OnNewGuestFrame(t, 0.0001, true);
        t += 1.0 / c.fps;
      }
      CHECK(pacer.LockedRefreshes() == c.expected_k);
      CHECK(dur == Approx((c.expected_k - 0.5) * kPeriod120).margin(1e-6));
    }
  }

  SECTION("60 FPS on 60 Hz display presents immediately without hold") {
    ProMotionFramePacer pacer;
    pacer.SetDisplayRefreshHz(60.0);
    double t = 10.0;
    double dur = 0.0;
    for (int i = 0; i < 12; ++i) {
      dur = pacer.OnNewGuestFrame(t, 0.0001, true);
      t += 1.0 / 60.0;
    }
    CHECK(pacer.LockedRefreshes() == 0);
    CHECK(dur == 0.0);
  }

  SECTION("transition from 30 FPS gameplay to 60 FPS menu unlocks immediately") {
    ProMotionFramePacer pacer;
    pacer.SetDisplayRefreshHz(kHz120);
    double t = 10.0;
    for (int i = 0; i < 12; ++i) {
      if (i > 0) t += 1.0 / 30.0;
      pacer.OnNewGuestFrame(t, 0.0001, true);
    }
    REQUIRE(pacer.LockedRefreshes() == 4);
    double dur = 0.0;
    for (int i = 0; i < 3; ++i) {
      t += 1.0 / 60.0;
      dur = pacer.OnNewGuestFrame(t, 0.0001, true);
    }
    CHECK(dur == 0.0);
    CHECK(pacer.LockedRefreshes() == 0);
    for (int i = 0; i < 10; ++i) {
      t += 1.0 / 60.0;
      dur = pacer.OnNewGuestFrame(t, 0.0001, true);
    }
    CHECK(pacer.LockedRefreshes() == 2);
    CHECK(dur == Approx(1.5 * kPeriod120).margin(1e-6));
  }

  SECTION("slightly faster 32 FPS producer is not throttled down to 30 FPS") {
    ProMotionFramePacer pacer;
    pacer.SetDisplayRefreshHz(kHz120);
    double t = 10.0;
    double dur = 0.0;
    for (int i = 0; i < 16; ++i) {
      dur = pacer.OnNewGuestFrame(t, 0.0001, true);
      t += 1.0 / 32.0;
    }
    CHECK(dur == 0.0);
    CHECK(pacer.LockedRefreshes() == 0);
  }

  SECTION("nextDrawable backpressure immediately disengages pacing and cools down") {
    ProMotionFramePacer pacer;
    pacer.SetDisplayRefreshHz(kHz120);
    double t = 10.0;
    for (int i = 0; i < 12; ++i) {
      pacer.OnNewGuestFrame(t, 0.0001, true);
      t += 1.0 / 30.0;
    }
    REQUIRE(pacer.LockedRefreshes() == 4);
    // Simulate a 6 ms nextDrawable wait -> immediate backoff.
    CHECK(pacer.OnNewGuestFrame(t, 0.006, true) == 0.0);
    CHECK(pacer.LockedRefreshes() == 0);
    // Stays disengaged during cooldown, then smoothly re-locks once drawables flow freely.
    for (int i = 0; i < ProMotionFramePacer::kBackoffCooldownFrames - 1; ++i) {
      t += 1.0 / 30.0;
      CHECK(pacer.OnNewGuestFrame(t, 0.0001, true) == 0.0);
    }
    t += 1.0 / 30.0;
    CHECK(pacer.OnNewGuestFrame(t, 0.0001, true) == Approx(3.5 * kPeriod120).margin(1e-6));
  }

  SECTION("vsync off and Low Power Mode refresh changes reset pacer cleanly") {
    ProMotionFramePacer pacer;
    pacer.SetDisplayRefreshHz(kHz120);
    double t = 10.0;
    for (int i = 0; i < 12; ++i) {
      pacer.OnNewGuestFrame(t, 0.0001, true);
      t += 1.0 / 30.0;
    }
    REQUIRE(pacer.LockedRefreshes() == 4);
    CHECK(pacer.OnNewGuestFrame(t, 0.0001, false) == 0.0);
    CHECK(pacer.LockedRefreshes() == 0);

    // Switch to 60 Hz Low Power Mode -> 30 FPS locks to 2 refreshes (25 ms).
    pacer.SetDisplayRefreshHz(60.0);
    double dur = 0.0;
    for (int i = 0; i < 12; ++i) {
      t += 1.0 / 30.0;
      dur = pacer.OnNewGuestFrame(t, 0.0001, true);
    }
    CHECK(pacer.LockedRefreshes() == 2);
    CHECK(dur == Approx(1.5 / 60.0).margin(1e-6));
  }
}

TEST_CASE("frame generation respects 120 Hz ProMotion refresh rate when vsync lock is off",
          "[gpu][ios][frame-gen]") {
  using Catch::Approx;
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  if (!device) {
    SKIP("no Metal device");
  }
  id<MTLCommandQueue> queue = [device newCommandQueue];
  MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:128
                                                                               height:128
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  td.storageMode = MTLStorageModePrivate;
  id<MTLTexture> color = [device newTextureWithDescriptor:td];
  REQUIRE(color != nil);

  rex_ios_set_backgrounded(false);
  fi::StopPresentThread();
  fi::ReleaseResources();
  REQUIRE(fi::Enable(1) == 1);

  // 120 Hz ProMotion (vsync_lock::DisplayGrid returns false, mimicking iOS).
  fi::SetDisplayRefreshHz(120.0);
  CHECK(fi::DisplayRefreshPeriod() == Approx(1.0 / 120.0).margin(1e-7));

  // Stream 60 FPS guest frames: on 120 Hz, RefreshesPerFrame == 2 -> generates midpoint frames.
  double t = 100.0;
  void* generated_120hz = nullptr;
  for (uint64_t f = 1; f <= 4; ++f) {
    generated_120hz = fi::Process((__bridge void*)device, (__bridge void*)queue, (__bridge void*)color, f, nullptr, 0, t);
    t += 1.0 / 60.0;
  }
  CHECK(generated_120hz != nullptr);

  // Switch to 60 Hz: at 60 FPS guest, RefreshesPerFrame == 1 -> no slot for generated frames.
  fi::SetDisplayRefreshHz(60.0);
  CHECK(fi::DisplayRefreshPeriod() == Approx(1.0 / 60.0).margin(1e-7));
  void* generated_60hz = fi::Process((__bridge void*)device, (__bridge void*)queue, (__bridge void*)color, 5, nullptr, 0, t);
  CHECK(generated_60hz == nullptr);

  // Verify ReleaseResources cleans up cleanly and Enable(0) disables generation.
  fi::Enable(0);
  fi::StopPresentThread();
  fi::ReleaseResources();
  [color release];
  [queue release];
  [device release];
}
