// SPDX-License-Identifier: 0BSD

/**
 * rex_gpu_trace_replay plugin export. See include/rex/graphics/trace/replay_api.h.
 */

#include "rex/graphics/metal/metal_graphics_system.h"
#include <rex/graphics/trace/replay_api.h>
#include <rex/logging.h>

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "frame_replay.h"

extern "C" __attribute__((visibility("default"))) int rex_gpu_trace_replay(
    const RexGpuTraceReplayOptions* options) {
  auto* graphics_system = rex::gpu::v10::metal::MetalGraphicsSystem::attached();
  // Callers built before race_frames existed pass the shorter struct.
  constexpr size_t kMinSize = offsetof(RexGpuTraceReplayOptions, race_frames);
  if (!graphics_system || !options || options->struct_size < kMinSize) {
    REXLOG_ERROR("rex_gpu_trace_replay: invalid arguments");
    return 1;
  }
  RexGpuTraceReplayOptions copy{};
  std::memcpy(&copy, options, std::min<size_t>(options->struct_size, sizeof(copy)));
  copy.struct_size = sizeof(copy);
  return rex::gpu::v10::trace::ReplayTrace(graphics_system, copy);
}
