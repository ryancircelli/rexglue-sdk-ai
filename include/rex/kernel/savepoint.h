// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint.h
 * @brief       Save points: the whole running title saved and loaded, in the same process or
 *              from a file at launch.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <rex/kernel/types/status.h>
#include <rex/platform.h>
#include <rex/types.h>

namespace rex::kernel::savepoint {

/**
 * The GPU part of a save point, set by the graphics backend that supports it (Metal). op 0 saves
 * on the command-processor thread at a safe point; op 1 applies a loaded state; op 2 and 3 hold
 * and release graphics interrupts while a load replaces the title under them.
 */
using GraphicsHook = bool (*)(void* gfx, int op, std::vector<u8>& state,
                              std::vector<u8>& gpu_pages);
REX_KERNEL_API void SetGraphicsHook(void* gfx, GraphicsHook hook);

/** The command processor calls this between packets; a pending request runs here. */
REX_KERNEL_API void AtSafePoint(u32 frame);

/** A guest VdSwap call may park here while a save point snapshots a render thread. */
REX_KERNEL_API void VdSwapSafePoint(X_HANDLE thread_handle);

/**
 * Live control: "save" and "load" keep a save point in memory and go back to it; "file PATH"
 * writes a save point file that a fresh launch loads with --kernel.load_savepoint. Waits up to
 * `timeout_ms` for a safe point. Returns "ok ..." or "error ...".
 */
REX_KERNEL_API std::string Control(std::string_view op, u32 timeout_ms = 100000);

/** Empty when a save-point file was written by this build and can be loaded. */
REX_KERNEL_API std::string Check(const std::string& path);

/**
 * Replaces the title, prepared but not started, with a save point file written by the same build.
 * Starts the restored threads. False, with the reason logged, when the file does not load.
 */
// Empty when `path` is a save point this build can load, else why not ("no file", "saved by another
// build of the game", ...). Reads only the header.
REX_KERNEL_API std::string Check(const std::string& path);

REX_KERNEL_API bool LoadAtLaunch(const std::string& path);

/** A guest thread calls this as it starts, so a save point knows its thread-local block. */
REX_KERNEL_API void NoteGuestThreadStart(X_HANDLE handle);

}  // namespace rex::kernel::savepoint
