/**
 * @file        tools/ppc_diff_fuzz/diff_fuzz_runtime.h
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Runs one guest function through recompiled (AOT) code and through the zero-JIT VM from the same
// seeded register file and scratch memory, and compares the architected state they leave.
// Shared by the ppc_diff_fuzz tool and the [ppc_diff_fuzz] Catch2 corpus test.

// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <rex/ppc/context.h>

namespace rex::ppc::vm {
class Vm;
}

namespace ppcfuzz {

inline constexpr uint32_t kCodeBase = 0x82010000;
inline constexpr uint32_t kSlotBytes = 0x400;    /**< Guest code per case: main, then helper. */
inline constexpr uint32_t kHelperOffset = 0x200; /**< Helper function offset inside a slot. */
inline constexpr uint32_t kScratchBase = 0x10000000;
inline constexpr uint32_t kScratchSize = 0x20000;
inline constexpr uint32_t kDataPointer = kScratchBase + 0x8000;   /**< Memory op base registers. */
inline constexpr uint32_t kStackPointer = kScratchBase + 0x10000; /**< Initial r1. */

/**
 * kExact: every register lives in PPCContext (the recompile-tests settings), so everything is
 * compared. kGame: the shipping codegen defaults, where r0, r11, r12, f0, v32-v63, CR, CTR and XER
 * are function locals and are not compared at return.
 */
enum class Profile : uint8_t { kExact = 0, kGame = 1 };

/** The architected state one run starts from or ends with. */
struct State {
  PPCContext ctx;
  uint8_t scratch[kScratchSize];
};

/** A 4 GiB guest address space, committed lazily by the host. */
class GuestMemory {
 public:
  GuestMemory();
  ~GuestMemory();
  GuestMemory(const GuestMemory&) = delete;
  GuestMemory& operator=(const GuestMemory&) = delete;
  uint8_t* base() const { return base_; }
  /** Writes big endian words at a guest address. */
  void PutCode(uint32_t address, const uint32_t* words, size_t count);

 private:
  uint8_t* base_ = nullptr;
};

using AotFn = void (*)(PPCContext& ctx, uint8_t* base);

/** Fills registers and scratch memory from a seed, biased toward edge values. */
void InitState(uint64_t seed, State& state);

/**
 * Seed tags encoded in the top 16 bits of a case seed so InitState can select a targeted
 * edge-value distribution while plain seeds keep the general distribution.
 */
inline constexpr uint64_t kSeedTagMask = 0xFFFF000000000000ull;
inline constexpr uint64_t kSeedTagFpEdge = 0xF9E0000000000000ull;
inline constexpr uint64_t kSeedTagVmxEdge = 0xF9E1000000000000ull;
inline constexpr uint64_t kSeedTagLoop = 0xF9E2000000000000ull;
inline constexpr uint64_t kSeedPayloadMask = 0x0000FFFFFFFFFFFFull;

/** Builds an FP edge-value seed with explicit FPSCR rounding mode (0..3) and VSCR NJ (0..1). */
inline constexpr uint64_t MakeFpEdgeSeed(uint64_t raw_seed, uint32_t rounding_mode,
                                         bool nj_mode) noexcept {
  return kSeedTagFpEdge | (static_cast<uint64_t>(rounding_mode & 3u) << 46) |
         (static_cast<uint64_t>(nj_mode ? 1u : 0u) << 45) | (raw_seed & 0x00001FFFFFFFFFFFull);
}

/** Builds a VMX128 edge-value seed. */
inline constexpr uint64_t MakeVmxEdgeSeed(uint64_t raw_seed) noexcept {
  return kSeedTagVmxEdge | (raw_seed & kSeedPayloadMask);
}

/** Builds a structured multi-block loop seed. */
inline constexpr uint64_t MakeLoopSeed(uint64_t raw_seed) noexcept {
  return kSeedTagLoop | (raw_seed & kSeedPayloadMask);
}

/** Runs recompiled code. Returns false if it faulted (the fault is caught). */
bool RunAot(AotFn fn, const State& in, GuestMemory& memory, State& out);
/** Runs the VM on code already placed at pc. Returns false on a fault or unlowered instruction. */
bool RunVm(rex::ppc::vm::Vm& vm, uint32_t pc, const State& in, GuestMemory& memory, State& out);

/** Why the last run on this thread failed: an exception message, "signal", or empty. */
const std::string& LastFault();

/** One differing field: "r3", "f1", "v64", "cr0", "xer.ca", "ctr", "mem[0x10008010]" ... */
struct FieldDiff {
  std::string field;
  std::string a; /**< Value in the first state (AOT). */
  std::string b; /**< Value in the second state (VM). */
};

/** Compares the fields a profile defines at return. Empty when they match bit for bit. */
std::vector<FieldDiff> Compare(const State& a, const State& b, Profile profile);

/** One line per difference, "field: aot=... vm=...". */
std::string FormatDiffs(const std::vector<FieldDiff>& diffs, const char* a_name = "aot",
                        const char* b_name = "vm");

/** One case of the build time corpus the Catch2 test replays. */
struct CorpusCase {
  const char* name;
  AotFn fn;
  const uint32_t* main;
  uint32_t main_count;
  const uint32_t* helper;
  uint32_t helper_count;
  uint32_t address;
  uint64_t seed;
  Profile profile;
};

}  // namespace ppcfuzz
