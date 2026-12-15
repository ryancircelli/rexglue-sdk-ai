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

#include <atomic>
#include <string>
#include <string_view>
#include <vector>

#include <rex/kernel/types/status.h>
#include <rex/platform.h>
#include <rex/types.h>

struct PPCContext;

namespace rex::kernel::savepoint {

/**
 * What a thread running guest code in the zero-JIT VM is doing, written by that thread and read by
 * a capture that has suspended it. A VM thread's state is all in PPCContext and guest memory, so a
 * capture needs only the guest import it is in: a load calls that import again and continues
 * the guest code at return_pc.
 */
struct VmThreadMark {
  std::atomic<u32> depth{0};      /**< VM entries from host code now running on the thread. */
  std::atomic<u32> import_pc{0};  /**< Guest import the innermost entry is calling; 0 = none. */
  std::atomic<u32> return_pc{0};  /**< Guest address the code continues at after that import. */
  std::atomic<u32> parked{0};     /**< Held at VmParkPoint, before the import ran. */
};

/** The calling thread's mark (made on first use, dropped when the thread ends). */
REX_KERNEL_API VmThreadMark& CurrentVmThreadMark();

/** The VM calls this before every import. A guest thread waits here while a save is captured. */
REX_KERNEL_API void VmParkPoint(VmThreadMark& mark);

/**
 * Enters a restored VM thread: calls the guest import at import_pc with ctx, then runs guest code
 * from return_pc until the thread's guest code returns. The VM sets it when it runs a title.
 */
using VmResumeFn = void (*)(PPCContext* ctx, u8* base, u32 import_pc, u32 return_pc);
REX_KERNEL_API void SetVmResume(VmResumeFn fn);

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
REX_KERNEL_API void NoteGuestThreadStart(u32 thread_id);

}  // namespace rex::kernel::savepoint
