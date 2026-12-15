/**
 * @file        ppc/vm/vm.h
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Zero-JIT PowerPC threaded VM. Guest code is lowered once per entry address into 16 byte VmInsn
// records that live in plain read/write data memory, then run by handlers that chain with
// [[clang::musttail]] calls. No page is ever written and executed, so it runs where JIT is banned.

#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/ppc/context.h>

namespace rex::ppc::vm {

struct VmInsn;
struct VmThread;

/**
 * The one handler signature. Every argument stays in its register (x0-x4 and d0 on arm64) across
 * every dispatch. fwd and ffwd are the values the last GPR and FPR writers stored, so a dependent
 * handler reads them without a round trip through PPCContext; th is the state of the current
 * Vm::Call.
 */
using HandlerFn = void (*)(PPCContext* ctx, uint8_t* base, const VmInsn* ip, uint64_t fwd,
                           VmThread* th, double ffwd);

/** Host function with the recompiled function ABI, for imports, AOT code and native hooks. */
using HostFn = void (*)(PPCContext& ctx, uint8_t* base);

/**
 * Entry slots: kEntrySlots distinct precompiled HostFn addresses, so a host that calls a guest
 * address through a plain HostFn (the kernel's function table) still tells the VM which address it
 * meant. Each slot is two instructions in one assembled block, with no symbol or relocation of its
 * own; slot i calls the handler set by SetEntrySlotHandler with i.
 */
inline constexpr uint32_t kEntrySlots = 0x22000;
using EntrySlotHandler = void (*)(PPCContext& ctx, uint8_t* base, uint32_t slot);
/** Sets the handler every slot calls. Set it before any slot runs. */
void SetEntrySlotHandler(EntrySlotHandler handler);
/** The host entry point of slot i, i < kEntrySlots. */
HostFn EntrySlot(uint32_t i);
/** The slot fn is, or -1 if fn is not an entry slot. */
int32_t EntrySlotIndex(HostFn fn);

/** One lowered operation. Register fields are VM slot numbers, imm is operation specific. */
struct alignas(16) VmInsn {
  HandlerFn fn;
  uint8_t rd, ra, rb, rc;
  uint32_t imm;
};
static_assert(sizeof(VmInsn) == 16);

/** LR value Call() installs; a return to it leaves the VM. */
inline constexpr uint32_t kVmExitAddress = 0xFFFFFFFCu;

struct VmOptions {
  bool fuse = true;            /**< Superinstruction fusion. Off gives one VmInsn per guest insn. */
  bool native_patterns = true; /**< Replace call targets that match a NativePatternMatcher entry. */
  uint32_t max_region = 1024;  /**< Guest instructions per translated region. */
  bool count_insns = false;    /**< Count executed guest instructions, see Vm::executed(). */
  bool log_faults = true;      /**< Print each unimplemented opcode the first time it runs. */
};

struct VmStats {
  uint64_t regions = 0;          /**< Translated regions. */
  uint64_t guest_insns = 0;      /**< Guest instructions lowered. */
  uint64_t vm_insns = 0;         /**< VmInsn records emitted, stubs included. */
  uint64_t fused = 0;            /**< Guest instruction pairs merged into one superinstruction. */
  uint64_t links = 0;            /**< Exit stubs patched into direct jumps. */
  uint64_t native_hooks = 0;     /**< Call targets bound to a native pattern. */
  uint64_t indirect_lookups = 0; /**< blr/bctr targets that missed the return cache. */
};

/** Binds known guest routines, by their exact instruction words, to a native host body. */
class NativePatternMatcher {
 public:
  struct Pattern {
    std::string name;
    std::vector<uint32_t> words; /**< Guest words at the routine entry. */
    std::vector<uint32_t> masks; /**< Bits of each word that must match, empty for all. */
    HostFn fn;                   /**< Must leave the same architected state the guest code does. */
  };

  void Add(Pattern pattern) { patterns_.push_back(std::move(pattern)); }

  /** The matcher preloaded with the byte memset and memcpy loops from XdkByteMemset/Memcpy. */
  static NativePatternMatcher WithDefaults();

  /** Returns the pattern whose words sit at guest pc, or null. */
  const Pattern* Match(const uint8_t* base, uint32_t pc) const;

  /** Guest words of the byte loop memset (r3 dst, r4 byte, r5 count) the default hook matches. */
  static const std::vector<uint32_t>& XdkByteMemset();
  /** Guest words of the byte loop memcpy (r3 dst, r4 src, r5 count) the default hook matches. */
  static const std::vector<uint32_t>& XdkByteMemcpy();

 private:
  std::vector<Pattern> patterns_;
};

/** One unimplemented instruction that guest code reached. */
struct VmFault {
  uint32_t pc;
  uint32_t word;
  uint64_t hits;
};

/**
 * Translates and runs guest code. Any number of threads may call into one Vm at once and share
 * its translations; translation and linking take a lock, execution does not. Translations stay
 * valid until the Vm is destroyed, so guest code must not be modified after it first runs.
 */
class Vm {
 public:
  explicit Vm(VmOptions options = {});
  ~Vm();
  Vm(const Vm&) = delete;
  Vm& operator=(const Vm&) = delete;

  /**
   * Calls into host code instead of guest code at pc, from bl, bctrl and region entry. Register
   * before the first Call that can reach pc: code translated earlier keeps calling the guest code.
   */
  void RegisterHostFunction(uint32_t pc, HostFn fn);
  /** True if pc runs host code, registered or bound by a native pattern. */
  bool IsHostFunction(uint32_t pc) const;
  void SetPatternMatcher(NativePatternMatcher matcher) { matcher_ = std::move(matcher); }
  /**
   * Asked for a host function at each translated entry and call target that has none registered,
   * after RegisterHostFunction and before the pattern matcher. Runs under the VM lock. Set it
   * before the first Call.
   */
  void SetHostResolver(std::function<HostFn(uint32_t pc)> resolver) {
    resolver_ = std::move(resolver);
  }

  /**
   * Runs the guest function at pc with ctx until it returns. ctx.lr is restored afterwards. Host
   * functions it calls may call Call again on the same thread.
   *
   * Every taken branch to the same or an earlier VM instruction (so every loop, whatever its
   * shape) checks ctx.stop_requested. Once it is set, the guest code stops there and Call throws
   * rex::ThreadStop, as recompiled code does at its host call boundaries.
   *
   * @return false if an unsupported instruction stopped it; fault_pc() has its address.
   */
  bool Call(PPCContext& ctx, uint8_t* base, uint32_t pc);

  /** Address and word of the last fault on the calling thread. */
  static uint32_t fault_pc();
  static uint32_t fault_word();
  /** A snapshot of the counters. */
  VmStats stats() const;
  const VmOptions& options() const { return options_; }
  /** Guest instructions run, when VmOptions::count_insns is set. */
  uint64_t executed() const { return executed_.load(std::memory_order_relaxed); }
  /** Every guest pc that has a translated entry, sorted. */
  std::vector<uint32_t> EntryPcs() const;
  /** Unimplemented instructions guest code reached, by pc. */
  std::vector<VmFault> Faults() const;

  /** True if the decoder lowers word to a handler; false means it would fault. */
  static bool CanLower(uint32_t word);

  /** The lowered entry for pc, translating it if needed. */
  const VmInsn* Lookup(uint32_t pc);

  // Handler side entry points and state, public so the handlers in vm.cpp need no friend list.
  const VmInsn* LookupLink(uint32_t pc);
  const VmInsn* LookupIndirect(uint32_t pc);
  void OnFault(uint32_t pc, uint32_t word);

  static constexpr size_t kMaxHostFunctions = 0x10000;
  std::unique_ptr<HostFn[]> host_fns_;
  std::atomic<uint64_t> executed_{0};

  /** Guest pc << 32 | arena index, 0 when empty. */
  static constexpr size_t kReturnCacheSize = 4096;
  uint64_t return_cache_[kReturnCacheSize];

 private:
  const VmInsn* LookupLocked(uint32_t pc);
  const VmInsn* Translate(uint32_t pc);
  int HostIndexLocked(uint32_t pc);
  void RegisterHostFunctionLocked(uint32_t pc, HostFn fn);
  VmInsn* Allocate(size_t count);

  mutable std::mutex mutex_;
  uint8_t* base_ = nullptr;
  VmStats stats_;
  VmOptions options_;
  NativePatternMatcher matcher_;
  std::function<HostFn(uint32_t)> resolver_;
  std::unordered_map<uint32_t, const VmInsn*> entries_;
  std::unordered_map<uint32_t, uint32_t> host_index_;
  uint32_t host_count_ = 0;
  std::unordered_map<uint32_t, VmFault> faults_;
  VmInsn* arena_ = nullptr;
  size_t arena_used_ = 0;
  void* mapping_ = nullptr;
  size_t mapping_size_ = 0;
};

/** Number of VmInsn records in one arena. The arena is aligned to its size, see vm.cpp. */
inline constexpr size_t kArenaInsns = size_t{1} << 21;

}  // namespace rex::ppc::vm
