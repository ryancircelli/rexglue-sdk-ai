// SPDX-License-Identifier: 0BSD
/**
 * @file        rex/bench.h
 *
 * Deterministic benchmark window (bench.frames): counts the work of exactly N presented frames,
 * measured inside the process at the frame boundaries: instructions, cycles and CPU time per thread
 * (and P/E core split), GPU time of the command buffers. With clock.frame_lock_hz the game does the
 * same work per frame however slow the frames are, so these totals compare builds even when several
 * runs share the machine. Results: the log line "[bench] done" and the JSON file bench.out.
 */
#pragma once

#include <rex/platform.h>
#include <rex/types.h>

namespace rex::bench {

/** Start the window bench.warmup_frames frames from now (where the app's scene begins, e.g. a
 *  route's start). Only the first call counts. No-op with bench.frames = 0. */
REX_API void Arm(const char* reason);
/** Each frame the guest presents: steps the frame-locked clock and drives the window. */
REX_API void OnFrame();
/** GPU time of one finished command buffer. */
REX_API void AddGpuNs(u64 ns);
REX_API bool Enabled();

}  // namespace rex::bench
