/**
 * @file        ppc/vm/vm_runtime_bridge.h
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Runs a loaded title's guest code in rexppc-vm instead of recompiled code. After
// TitleRuntime::Load, Install binds every XEX import thunk to the real kernel or XAM export and
// registers a VM entry for every guest function in the function table, so the main thread, kernel
// threads, APCs, DPCs and callbacks all enter the VM. Nothing is generated at run time: the
// entries are the VM's precompiled entry slots (see EntrySlot in vm.h).

#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <rex/ppc/vm/vm.h>
#include <rex/result.h>

namespace rex::kernel {
class TitleRuntime;
class XEXModule;
}  // namespace rex::kernel

namespace rex::ppc::vm {

/** Guest entries the bridge can register: entry slots 0 to kGuestEntrySlots - 1. */
inline constexpr uint32_t kGuestEntrySlots = 0x20000;
/** Imports the bridge can bind: the entry slots after the guest entries. */
inline constexpr uint32_t kImportSlots = 0x2000;
static_assert(kGuestEntrySlots + kImportSlots == kEntrySlots);

struct BridgeImport {
  uint32_t thunk = 0;
  uint16_t ordinal = 0;
  std::string library;
  std::string name;
  PPCFunc* fn = nullptr; /**< Null when the runtime has no implementation. */
  uint64_t calls = 0;
  uint64_t first_call = 0; /**< 1 based order of the first call, 0 when never called. */
};

class RuntimeBridge {
 public:
  explicit RuntimeBridge(VmOptions options = {});
  ~RuntimeBridge();
  RuntimeBridge(const RuntimeBridge&) = delete;
  RuntimeBridge& operator=(const RuntimeBridge&) = delete;

  /**
   * Binds the loaded executable of runtime to the VM. Call after TitleRuntime::Load and before
   * Launch, with a runtime built from an empty PPCImage (no recompiled code). Only one bridge may
   * be installed at a time.
   */
  [[nodiscard]] Result<void> Install(rex::kernel::TitleRuntime& runtime);

  /** Registers a native or AOT function the VM calls instead of the guest code at pc. */
  void AddNativeFunction(uint32_t pc, PPCFunc* fn) { vm_.RegisterHostFunction(pc, fn); }

  Vm& vm() { return vm_; }
  uint32_t entry_point() const { return entry_point_; }
  /** Guest function starts from the executable's .pdata. */
  const std::vector<uint32_t>& functions() const { return functions_; }
  /** Imports with call counts. Counts are read without a lock and may lag a little. */
  std::vector<BridgeImport> Imports() const;
  /** Guest entries the kernel called (threads, callbacks), in first call order. */
  std::vector<uint32_t> EnteredFromHost() const;
  /** Guest entries registered in the function table. */
  uint32_t EntryCount() const;

  /** Prints what ran: VM counters, functions reached, imports called in order, faults. */
  void WriteReport(std::FILE* out) const;

  // Entry slot side, public so the slot handler in vm_runtime_bridge.cpp needs no friend list.
  void EnterGuest(uint32_t pc, PPCContext& ctx, uint8_t* base);
  void CallImport(uint32_t slot, PPCContext& ctx, uint8_t* base);

 private:
  struct State;
  bool RegisterEntry(uint32_t pc);
  void RegisterCodePointers(const PPCContext& ctx);
  /** True if the title could read address now: mapped, committed and readable. */
  bool Readable(uint32_t address) const;
  std::vector<uint32_t> FindCodeAddresses(const rex::kernel::XEXModule& xex) const;

  Vm vm_;
  std::unique_ptr<State> state_;
  uint32_t entry_point_ = 0;
  uint32_t code_begin_ = 0;
  uint32_t code_end_ = 0;
  std::vector<uint32_t> functions_;
};

}  // namespace rex::ppc::vm
