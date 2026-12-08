// SPDX-License-Identifier: 0BSD
/**
 * @file        gpu/frame_grab.h
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <vector>

#include <rex/module.h>
#include <rex/types.h>

namespace rex::gpu {

/** Frame captures for "Report a Glitch". Served by renderers that can read their output back. */
REX_DECLARE_INTERFACE(IFrameGrab, 1)
  /**
   * Reads back the last guest image (before any overlay) as R8G8B8A8 rows `stride` bytes apart.
   * Call from a thread that is neither the UI thread nor the GPU thread.
   *
   * @return False when there is no guest image yet.
   */
  [[nodiscard]] virtual bool GrabGuestFrame(u32& width, u32& height, u32& stride,
                                            std::vector<u8>& rgba) = 0;
  /**
   * Records the next guest frame as a GPU trace and moves it into `into`. Blocks until the trace
   * is written or `timeout_ms` passed; call off the UI and GPU threads.
   *
   * @return The trace file, empty when no frame was swapped in time or the recorder is off.
   */
  [[nodiscard]] virtual std::filesystem::path TraceNextFrame(const std::filesystem::path& into,
                                                             u32 timeout_ms) = 0;
};

}  // namespace rex::gpu
