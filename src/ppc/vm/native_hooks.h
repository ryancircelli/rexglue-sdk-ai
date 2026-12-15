/**
 * @file        ppc/vm/native_hooks.h
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Native bodies for the Xbox 360 C runtime routines every title links (memcpy, memset, wcslen and
// a few string routines). A routine is found by its whole body: length, first word and an FNV-1a
// 64 hash of its instruction bytes, so no guest code is kept here and a routine that differs by a
// single bit is left to the VM. Each body leaves memory, r3, r1, r2, LR and every non-volatile
// register exactly as the guest routine does; volatile registers (r0, r4-r12, CTR, XER, cr0, cr1,
// cr5-cr7) are not reproduced, which the PowerPC ABI allows. A copy or fill the native path cannot
// do exactly (overlapping ranges, MMIO, a range that crosses into the 0xE0000000 view) runs the
// title's own routine in the VM.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include <rex/ppc/vm/vm.h>

namespace rex::ppc::vm {

/** One runtime routine, identified by its whole body. */
struct NativeHook {
  const char* name;
  uint32_t words; /**< Body length in instructions, entry to last blr. */
  uint32_t first; /**< First instruction word, checked before hashing. */
  uint64_t fnv;   /**< FNV-1a 64 of the body's big endian bytes. */
  /** Runs the routine natively. False when it cannot be done exactly; the guest body runs then. */
  bool (*run)(PPCContext& ctx, uint8_t* base);
  /** Applies the body's first instruction before the guest body resumes at entry + 4. */
  void (*enter)(PPCContext& ctx, uint8_t* base);
};

/** The routines found in the XDK runtime of retail titles. */
std::span<const NativeHook> DefaultNativeHooks();

/** FNV-1a 64 of the words guest instructions at pc, as NativeHook::fnv. */
uint64_t NativeHookFingerprint(const uint8_t* base, uint32_t pc, uint32_t words);

/**
 * Binds every routine of hooks found in the code range [begin, end) to its native body. A routine
 * only counts where the word before it ends the previous code (padding, blr, b or bctr). Call it
 * for each module before its code first runs, as RegisterHostFunction requires.
 *
 * @return Routines bound.
 */
size_t InstallNativeHooks(Vm& vm, uint8_t* base, uint32_t begin, uint32_t end,
                          std::span<const NativeHook> hooks = DefaultNativeHooks());

struct NativeHookStat {
  std::string name;
  uint64_t sites = 0;     /**< Routines bound. */
  uint64_t calls = 0;     /**< Calls that reached them. */
  uint64_t fallbacks = 0; /**< Calls the title's own routine ran. */
};
/** Counters by routine name, over every Vm. */
std::vector<NativeHookStat> NativeHookStats();
/** Prints NativeHookStats, one line per routine. */
void WriteNativeHookReport(std::FILE* out);

}  // namespace rex::ppc::vm
