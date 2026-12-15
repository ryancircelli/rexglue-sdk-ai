/**
 * @file        ppc/vm/vm_runtime_bridge.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ppc/vm/vm_runtime_bridge.h>

#include <rex/kernel/export.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/module.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/savepoint.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>
#include <rex/ppc/image.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "native_hooks.h"

namespace rex::ppc::vm {
namespace {

std::atomic<RuntimeBridge*> g_bridge{nullptr};
uint32_t g_entry_pcs[kGuestEntrySlots];

// Each entry slot is a distinct precompiled function, so the kernel's PPCFunc* names one guest pc
// (slots below kGuestEntrySlots) or one import.
void EnterSlot(PPCContext& ctx, uint8_t* base, uint32_t slot) {
  RuntimeBridge* bridge = g_bridge.load(std::memory_order_relaxed);
  if (slot < kGuestEntrySlots)
    bridge->EnterGuest(g_entry_pcs[slot], ctx, base);
  else
    bridge->CallImport(slot - kGuestEntrySlots, ctx, base);
}

PPCFunc* GuestSlot(uint32_t i) {
  return EntrySlot(i);
}
PPCFunc* ImportSlot(uint32_t i) {
  return EntrySlot(kGuestEntrySlots + i);
}

using kernel::savepoint::VmThreadMark;

// Marks the thread's VM level for a save point: entering clears the import of the level below,
// leaving puts it back. Fields go before depth on entry and after it on exit, so a suspended
// thread never shows depth 1 with an inner level's import.
struct VmLevel {
  VmThreadMark& mark = kernel::savepoint::CurrentVmThreadMark();
  const uint32_t import_pc = mark.import_pc.load(std::memory_order_relaxed);
  const uint32_t return_pc = mark.return_pc.load(std::memory_order_relaxed);
  VmLevel() {
    mark.import_pc.store(0, std::memory_order_relaxed);
    mark.depth.fetch_add(1, std::memory_order_release);
  }
  ~VmLevel() {
    mark.depth.fetch_sub(1, std::memory_order_release);
    mark.return_pc.store(return_pc, std::memory_order_relaxed);
    mark.import_pc.store(import_pc, std::memory_order_release);
  }
};

// The import a level is calling; return_pc first so a set import_pc always has its return.
struct InImport {
  VmThreadMark& mark = kernel::savepoint::CurrentVmThreadMark();
  const uint32_t import_pc = mark.import_pc.load(std::memory_order_relaxed);
  const uint32_t return_pc = mark.return_pc.load(std::memory_order_relaxed);
  InImport(uint32_t pc, uint32_t ret) {
    mark.return_pc.store(ret, std::memory_order_relaxed);
    mark.import_pc.store(pc, std::memory_order_release);
  }
  ~InImport() {
    mark.import_pc.store(import_pc, std::memory_order_release);
    mark.return_pc.store(return_pc, std::memory_order_relaxed);
  }
};

void ResumeVmThread(PPCContext* ctx, uint8_t* base, uint32_t import_pc, uint32_t return_pc) {
  g_bridge.load(std::memory_order_acquire)->ResumeAtImport(import_pc, return_pc, *ctx, base);
}

uint32_t LoadBE32(const uint8_t* base, uint32_t ea) {
  uint32_t v;
  std::memcpy(&v, base + ea, 4);
  return std::byteswap(v);
}

}  // namespace

struct RuntimeBridge::State {
  State() { imports.reserve(kImportSlots); }  // CallImport indexes it without the lock
  kernel::FunctionDispatcher* dispatcher = nullptr;
  kernel::GuestAddressSpace* space = nullptr;
  uint8_t* base = nullptr;
  std::mutex mutex;
  std::unordered_map<uint32_t, uint32_t> entry_slots;  // guest pc -> entry slot
  uint32_t next_entry = 0;
  bool pool_full_logged = false;
  std::vector<BridgeImport> imports;
  std::unique_ptr<std::atomic<uint64_t>[]> calls{new std::atomic<uint64_t>[kImportSlots]()};
  std::unique_ptr<std::atomic<uint64_t>[]> first{new std::atomic<uint64_t>[kImportSlots]()};
  std::atomic<uint64_t> call_order{0};
  std::vector<uint32_t> entered;
  std::unordered_set<uint32_t> entered_set;
  std::unordered_set<uint32_t> missing_logged;
  // Code ranges of the executable and the guest DLLs, append only (read without the lock).
  static constexpr size_t kMaxCodeRanges = 64;
  std::pair<uint32_t, uint32_t> ranges[kMaxCodeRanges] = {};
  std::atomic<size_t> range_count{0};
  std::vector<GuestModule> modules;
};

RuntimeBridge::RuntimeBridge(VmOptions options) : vm_(options), state_(std::make_unique<State>()) {}

RuntimeBridge::~RuntimeBridge() {
  RuntimeBridge* self = this;
  if (g_bridge.compare_exchange_strong(self, nullptr))
    kernel::savepoint::SetVmResume(nullptr);
}

Result<void> RuntimeBridge::Install(kernel::TitleRuntime& runtime) {
  RuntimeBridge* expected = nullptr;
  if (!g_bridge.compare_exchange_strong(expected, this))
    return Err(ErrorCategory::kRuntime, "another VM bridge is installed");
  SetEntrySlotHandler(&EnterSlot);
  kernel::savepoint::SetVmResume(&ResumeVmThread);

  const auto exe = runtime.GetModuleRegistry().GetExecutable();
  if (!exe)
    return Err(ErrorCategory::kRuntime, "no executable is loaded");
  auto module = runtime.GetObjectTable().Get<kernel::ModuleObject>(*exe);
  kernel::XEXModule* xex = module ? module->GetXEX() : nullptr;
  if (!xex)
    return Err(ErrorCategory::kRuntime, "the executable is not an XEX");

  State& s = *state_;
  s.base = runtime.GetMembase().GetBase();
  s.dispatcher = xex->GetFunctionDispatcher();
  s.space = s.dispatcher->GetAddressSpace();
  entry_point_ = xex->GetEntryPoint();

  // Host functions the kernel allocated thunks for are found through the function table.
  vm_.SetHostResolver([this](uint32_t pc) -> HostFn {
    // Runs under the VM lock, so it must not take the bridge lock.
    PPCFunc* fn = state_->dispatcher->GetFunction(pc);
    if (!fn)
      return nullptr;
    // A guest entry of another pc: a thunk the kernel allocated for a guest DLL export
    // (XexGetProcedureAddress), entered like any callback. Its own pc's entry stays guest code.
    const int slot = EntrySlotIndex(fn);
    return slot < 0 || (static_cast<uint32_t>(slot) < kGuestEntrySlots && g_entry_pcs[slot] != pc)
               ? fn
               : nullptr;
  });
  REX_TRY_VOID(AddModule(*xex, /*executable=*/true));

  // Guest DLLs loaded later (XexLoadImage) have no recompiled library: the VM runs them too.
  s.dispatcher->SetGuestModuleLoader([](const kernel::XEXModule& dll) {
    RuntimeBridge* bridge = g_bridge.load(std::memory_order_acquire);
    if (!bridge)
      return false;
    if (!bridge->AddModule(dll, /*executable=*/false)) {
      std::fprintf(stderr, "[ppc-vm] guest module %s could not be registered\n",
                   dll.GetName().c_str());
      return false;
    }
    return true;
  });
  return Ok();
}

Result<void> RuntimeBridge::AddModule(const kernel::XEXModule& xex, bool executable) {
  State& s = *state_;
  uint32_t begin = UINT32_MAX, end = 0;
  for (const auto& section : xex.GetBinarySections()) {
    if (!section.executable)
      continue;
    begin = std::min(begin, section.virtual_address);
    end = std::max(end, section.virtual_address + section.virtual_size);
  }
  if (end <= begin)
    return Err(ErrorCategory::kRuntime, std::format("{} has no code section", xex.GetName()));
  if (!s.dispatcher->InitializeFunctionTable(begin, end - begin, xex.GetBaseAddress(),
                                             xex.GetImageSize(), executable))
    return Err(ErrorCategory::kRuntime,
               std::format("the function table of {} cannot be initialized", xex.GetName()));
  {
    std::lock_guard lock(s.mutex);
    const size_t n = s.range_count.load(std::memory_order_relaxed);
    if (n == State::kMaxCodeRanges)
      return Err(ErrorCategory::kRuntime, "too many guest modules");
    s.ranges[n] = {begin, end};
    s.range_count.store(n + 1, std::memory_order_release);
  }
  if (executable) {
    code_begin_ = begin;
    code_end_ = end;
  }

  // Imports: each kernel or XAM thunk calls the real export through a counting entry slot.
  for (const auto& library : xex.GetImportLibraries()) {
    const auto module_id = kernel::ModuleFromName(library.name);
    for (const auto& import : library.imports) {
      if (!import.thunk_address)
        continue;
      if (!module_id && import.value_address) {
        // Another guest module's export: the loader put its address in the value slot. The thunk
        // becomes the console loader's jump to it (lis r11, ori r11, mtctr r11, bctr), run as
        // guest code.
        const uint32_t target = LoadBE32(s.base, import.value_address);
        if (target & 0xFFFF0000u) {  // still the import record (type << 24 | ordinal) if not
          // Code pages are read-only: lift that around the write, as the kernel's slot patch does.
          kernel::BaseHeap* heap = s.space->LookupHeap(import.thunk_address);
          const uint32_t page_size = heap ? heap->GetPageSize() : 0;
          const uint32_t page = import.thunk_address & ~(page_size - 1);
          const uint32_t length = ((import.thunk_address + 16 + page_size - 1) & ~(page_size - 1)) - page;
          uint32_t previous = 0;
          const bool unlocked =
              heap && heap->Protect(page, length, kernel::kMemoryProtectRead | kernel::kMemoryProtectWrite,
                                    &previous);
          WriteImportThunk(s.base, import.thunk_address, target);
          if (unlocked)
            heap->Protect(page, length, previous);
          continue;
        }
      }
      BridgeImport b;
      b.thunk = import.thunk_address;
      b.ordinal = import.ordinal;
      b.library = library.name;
      const kernel::ExportEntry* e =
          module_id ? kernel::FindByOrdinal(*module_id, import.ordinal) : nullptr;
      b.name = e ? std::string(e->name) : std::format("{}@{:#x}", library.name, import.ordinal);
      b.fn = e ? e->fn : nullptr;
      uint32_t slot;
      {
        std::lock_guard lock(s.mutex);
        if (s.imports.size() == kImportSlots)
          return Err(ErrorCategory::kRuntime, "the import trampoline pool is full");
        slot = static_cast<uint32_t>(s.imports.size());
        s.imports.push_back(b);
      }
      vm_.RegisterHostFunction(b.thunk, ImportSlot(slot));
      if (b.fn && b.thunk >= begin && b.thunk < end)
        s.dispatcher->SetFunction(b.thunk, b.fn);
    }
  }

  // Guest functions: the entry point (a DLL's DllMain) first, then every .pdata function, then
  // every other code address the module names, while slots last.
  const uint32_t entry = xex.GetEntryPoint();
  if (entry)
    RegisterEntry(entry);
  std::vector<uint32_t> functions;
  const uint32_t pdata = xex.GetExceptionDirectoryAddress();
  const uint32_t pdata_size = xex.GetExceptionDirectorySize();
  for (uint32_t off = 0; pdata && off + 8 <= pdata_size; off += 8) {
    const uint32_t pc = LoadBE32(s.base, pdata + off);
    if (pc >= begin && pc < end)
      functions.push_back(pc);
  }
  std::ranges::sort(functions);
  functions.erase(std::ranges::unique(functions).begin(), functions.end());
  for (uint32_t pc : functions)
    RegisterEntry(pc);
  for (uint32_t pc : FindCodeAddresses(xex, begin, end))
    RegisterEntry(pc);
  if (executable) {
    functions_ = std::move(functions);
  } else {
    std::fprintf(stderr,
                 "[ppc-vm] guest module %s: code 0x%08X-0x%08X, %zu .pdata functions, entry "
                 "0x%08X\n",
                 xex.GetName().c_str(), begin, end, functions.size(), entry);
    std::lock_guard lock(s.mutex);
    s.modules.push_back({xex.GetName(), begin, end, entry, functions.size()});
  }
  InstallNativeHooks(vm_, s.base, begin, end);
  // shortcut: an unloaded DLL keeps its ranges and entries; fine while titles keep their DLLs.
  return Ok();
}

bool RuntimeBridge::InCode(uint32_t address) const {
  if (address & 3)
    return false;
  const size_t n = state_->range_count.load(std::memory_order_acquire);
  for (size_t i = 0; i < n; ++i)
    if (address >= state_->ranges[i].first && address < state_->ranges[i].second)
      return true;
  return false;
}

std::vector<RuntimeBridge::GuestModule> RuntimeBridge::Modules() const {
  std::lock_guard lock(state_->mutex);
  return state_->modules;
}

std::vector<uint32_t> RuntimeBridge::FindCodeAddresses(const kernel::XEXModule& xex,
                                                       uint32_t begin, uint32_t end) const {
  // A kernel or XAM callback is a code address the title named: a .pdata start, a word in its data
  // (vtables, callback tables), or a lis + addi/ori pair in its code. However deep in a struct the
  // title later stores it, it is one of these, so registering them all up front leaves only
  // computed addresses to RegisterCodePointers. Addresses never called only cost a slot.
  const uint8_t* base = state_->base;
  const auto in_code = [begin, end](uint32_t v) { return v >= begin && v < end && !(v & 3); };
  std::vector<uint32_t> out;
  for (const auto& section : xex.GetBinarySections()) {
    uint32_t hi[32] = {};
    uint32_t hi_pc[32] = {};  // where each register's lis was, 0 for none
    for (uint32_t off = 0; off + 4 <= section.virtual_size; off += 4) {
      const uint32_t pc = section.virtual_address + off;
      const uint32_t w = LoadBE32(base, pc);
      if (!section.executable) {
        if (in_code(w))
          out.push_back(w);
        continue;
      }
      const uint32_t op = w >> 26, rt = (w >> 21) & 31, ra = (w >> 16) & 31;
      if (op == 15 && ra == 0) {  // lis rT, hi
        hi[rt] = w << 16;
        hi_pc[rt] = pc;
        continue;
      }
      // addi rT, rA, lo or ori rA, rS(rt), lo, within 16 instructions of the lis
      const bool addi = op == 14 && ra != 0;
      const uint32_t src = addi ? ra : rt;
      if (!addi && op != 24)
        continue;
      if (!hi_pc[src] || pc - hi_pc[src] > 64)
        continue;
      const uint32_t v =
          addi ? hi[src] + static_cast<uint32_t>(static_cast<int16_t>(w)) : hi[src] | (w & 0xFFFF);
      if (in_code(v))
        out.push_back(v);
    }
  }
  std::ranges::sort(out);
  out.erase(std::ranges::unique(out).begin(), out.end());
  return out;
}

uint32_t RuntimeBridge::EntryCount() const {
  std::lock_guard lock(state_->mutex);
  return state_->next_entry;
}

bool RuntimeBridge::RegisterEntry(uint32_t pc) {
  State& s = *state_;
  if (vm_.IsHostFunction(pc))  // before the bridge lock: the VM lock is always taken first
    return true;
  uint32_t slot;
  {
    std::lock_guard lock(s.mutex);
    if (s.entry_slots.contains(pc))
      return true;
    if (s.next_entry == kGuestEntrySlots) {
      if (!s.pool_full_logged) {
        s.pool_full_logged = true;
        std::fprintf(stderr, "[ppc-vm] guest entry pool full (%u slots)\n", kGuestEntrySlots);
      }
      return false;
    }
    slot = s.next_entry++;
    g_entry_pcs[slot] = pc;
    s.entry_slots[pc] = slot;
  }
  return s.dispatcher->SetFunction(pc, GuestSlot(slot));
}

bool RuntimeBridge::Readable(uint32_t address) const {
  // TryTranslateVirtual checks only the protect bits, which a reserved page carries before it is
  // committed; reading such a page faults, so the commit state must be checked too.
  kernel::BaseHeap* heap = state_->space->LookupHeap(address);
  kernel::HeapAllocation info{};
  return heap && state_->space->TryTranslateVirtual<const uint8_t*>(address) &&
         heap->QueryRegionInfo(address, &info) && (info.state & kernel::kMemoryAllocationCommit);
}

void RuntimeBridge::RegisterCodePointers(const PPCContext& ctx) {
  // Backstop for callbacks FindCodeAddresses cannot see (an address the title computes): the
  // argument registers and the first words of the memory they point to.
  constexpr uint32_t kStructWords = 16;
  const auto consider = [this](uint32_t v) {
    if (!InCode(v))
      return;
    bool known;
    {
      std::lock_guard lock(state_->mutex);
      known = state_->entry_slots.contains(v);
    }
    if (!known && !state_->dispatcher->GetFunction(v))
      RegisterEntry(v);
  };
  const PPCRegister* args[] = {&ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6,
                               &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10};
  for (const PPCRegister* r : args) {
    const uint32_t v = r->u32;
    consider(v);
    if (InCode(v))
      continue;
    // Both ends of the struct must be readable: TryTranslateVirtual checks one page at a time.
    const auto* words = state_->space->TryTranslateVirtual<const rex::be_u32*>(v);
    if (words && Readable(v) && Readable(v + 4 * (kStructWords - 1)))
      for (uint32_t i = 0; i < kStructWords; ++i)
        consider(words[i]);
  }
}

void RuntimeBridge::EnterGuest(uint32_t pc, PPCContext& ctx, uint8_t* base) {
  {
    std::lock_guard lock(state_->mutex);
    if (state_->entered_set.insert(pc).second)
      state_->entered.push_back(pc);
  }
  VmLevel level;
  if (!vm_.Call(ctx, base, pc)) {
    std::fprintf(stderr,
                 "[ppc-vm] guest code entered at 0x%08X stopped at unimplemented opcode 0x%08X "
                 "(guest PC 0x%08X)\n",
                 pc, Vm::fault_word(), Vm::fault_pc());
  }
}

void RuntimeBridge::CallImport(uint32_t slot, PPCContext& ctx, uint8_t* base) {
  State& s = *state_;
  const BridgeImport& imp = s.imports[slot];
  if (s.calls[slot].fetch_add(1, std::memory_order_relaxed) == 0)
    s.first[slot].store(s.call_order.fetch_add(1, std::memory_order_relaxed) + 1,
                        std::memory_order_relaxed);
  RegisterCodePointers(ctx);
  // The VM set lr to the guest return address (HostCall) or the caller's (a tail call's bctr).
  InImport in_import(imp.thunk, static_cast<uint32_t>(ctx.lr));
  kernel::savepoint::VmParkPoint(in_import.mark);
  if (imp.fn) {
    imp.fn(ctx, base);
    return;
  }
  {
    std::lock_guard lock(s.mutex);
    if (s.missing_logged.insert(slot).second)
      std::fprintf(stderr, "[ppc-vm] import %s has no implementation, returning 0\n",
                   imp.name.c_str());
  }
  ctx.r3.u64 = 0;
}

void RuntimeBridge::ResumeAtImport(uint32_t import_pc, uint32_t return_pc, PPCContext& ctx,
                                   uint8_t* base) {
  uint32_t slot = UINT32_MAX;
  {
    std::lock_guard lock(state_->mutex);
    for (size_t i = 0; i < state_->imports.size(); ++i)
      if (state_->imports[i].thunk == import_pc)
        slot = static_cast<uint32_t>(i);
  }
  if (slot == UINT32_MAX) {
    std::fprintf(stderr, "[ppc-vm] restored thread waits in unknown import 0x%08X\n", import_pc);
    return;
  }
  std::fprintf(stderr, "[ppc-vm] restored thread calls %s again (0x%08X, r3 0x%08X), then 0x%08X\n",
               state_->imports[slot].name.c_str(), import_pc, ctx.r3.u32, return_pc);
  {
    VmLevel level;
    ctx.lr = return_pc;
    CallImport(slot, ctx, base);
  }
  // A return to the exit address ends the thread, as the guest function's own return would.
  if (return_pc != kVmExitAddress)
    EnterGuest(return_pc, ctx, base);
}

std::vector<BridgeImport> RuntimeBridge::Imports() const {
  std::vector<BridgeImport> out;
  {
    std::lock_guard lock(state_->mutex);
    out = state_->imports;
  }
  for (size_t i = 0; i < out.size(); ++i) {
    out[i].calls = state_->calls[i].load(std::memory_order_relaxed);
    out[i].first_call = state_->first[i].load(std::memory_order_relaxed);
  }
  return out;
}

std::vector<uint32_t> RuntimeBridge::EnteredFromHost() const {
  std::lock_guard lock(state_->mutex);
  return state_->entered;
}

void RuntimeBridge::WriteReport(std::FILE* out) const {
  const VmStats st = vm_.stats();
  const std::vector<uint32_t> entries = vm_.EntryPcs();
  size_t reached = 0;
  for (uint32_t pc : functions_)
    reached += std::ranges::binary_search(entries, pc);

  std::fprintf(out, "== ppc-vm boot report ==\n");
  std::fprintf(out, "entry point            0x%08X\n", entry_point_);
  std::fprintf(out, "code range             0x%08X-0x%08X\n", code_begin_, code_end_);
  std::fprintf(out, ".pdata functions       %zu\n", functions_.size());
  std::fprintf(out, "guest entries          %u of %u slots\n", EntryCount(), kGuestEntrySlots);
  for (const GuestModule& m : Modules())
    std::fprintf(out, "guest DLL              %s 0x%08X-0x%08X, %zu .pdata functions\n",
                 m.name.c_str(), m.code_begin, m.code_end, m.functions);
  std::fprintf(out, "functions reached      %zu (translated entry at a .pdata start)\n", reached);
  std::fprintf(out, "regions translated     %llu\n", static_cast<unsigned long long>(st.regions));
  std::fprintf(out, "guest insns lowered    %llu\n",
               static_cast<unsigned long long>(st.guest_insns));
  std::fprintf(out, "vm insns emitted       %llu (fused pairs %llu)\n",
               static_cast<unsigned long long>(st.vm_insns),
               static_cast<unsigned long long>(st.fused));
  std::fprintf(out, "stub links             %llu, indirect misses %llu, native hooks %llu\n",
               static_cast<unsigned long long>(st.links),
               static_cast<unsigned long long>(st.indirect_lookups),
               static_cast<unsigned long long>(st.native_hooks));
  WriteNativeHookReport(out);
  if (vm_.options().count_insns)
    std::fprintf(out, "guest insns executed   %llu\n",
                 static_cast<unsigned long long>(vm_.executed()));

  const auto entered = EnteredFromHost();
  std::fprintf(out, "guest entries from host: %zu\n", entered.size());
  for (uint32_t pc : entered)
    std::fprintf(out, "  0x%08X%s\n", pc, pc == entry_point_ ? " (XEX entry point)" : "");

  auto imports = Imports();
  size_t called = 0;
  for (const auto& i : imports)
    called += i.calls != 0;
  std::fprintf(out, "imports: %zu bound, %zu called\n", imports.size(), called);
  std::ranges::sort(imports, {},
                    [](const BridgeImport& i) { return i.first_call ? i.first_call : UINT64_MAX; });
  for (const auto& i : imports) {
    if (!i.calls)
      break;
    std::fprintf(out, "  #%-4llu %-40s %10llu calls%s\n",
                 static_cast<unsigned long long>(i.first_call), i.name.c_str(),
                 static_cast<unsigned long long>(i.calls), i.fn ? "" : "  (no implementation)");
  }

  const auto faults = vm_.Faults();
  std::fprintf(out, "unimplemented opcodes reached: %zu\n", faults.size());
  for (const auto& f : faults)
    std::fprintf(out, "  pc 0x%08X word 0x%08X primary %u xo %u hits %llu\n", f.pc, f.word,
                 f.word >> 26, (f.word >> 1) & 0x3FF, static_cast<unsigned long long>(f.hits));
}

}  // namespace rex::ppc::vm
