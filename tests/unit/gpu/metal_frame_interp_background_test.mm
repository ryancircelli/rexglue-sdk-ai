// SPDX-License-Identifier: BSD-3-Clause
// Frame generation's present thread across an iOS background: it commits nothing while the host is backgrounded,
// picks up again on resume, and stops without a deadlock while still backgrounded. The lifecycle flag is the real
// librexbase one; the layer has no window.

#include "rex/ui/metal/metal_frame_interp.h"

#include <rex/ui/ios_host_surface_c.h>

#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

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
