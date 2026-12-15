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

uint32_t LoadBE32(const uint8_t* base, uint32_t ea) {
  uint32_t v;
  std::memcpy(&v, base + ea, 4);
  return std::byteswap(v);
}

}  // namespace

struct RuntimeBridge::State {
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
};

RuntimeBridge::RuntimeBridge(VmOptions options) : vm_(options), state_(std::make_unique<State>()) {}

RuntimeBridge::~RuntimeBridge() {
  RuntimeBridge* self = this;
  g_bridge.compare_exchange_strong(self, nullptr);
}

Result<void> RuntimeBridge::Install(kernel::TitleRuntime& runtime) {
  RuntimeBridge* expected = nullptr;
  if (!g_bridge.compare_exchange_strong(expected, this))
    return Err(ErrorCategory::kRuntime, "another VM bridge is installed");
  SetEntrySlotHandler(&EnterSlot);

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

  code_begin_ = UINT32_MAX;
  code_end_ = 0;
  for (const auto& section : xex->GetBinarySections()) {
    if (!section.executable)
      continue;
    code_begin_ = std::min(code_begin_, section.virtual_address);
    code_end_ = std::max(code_end_, section.virtual_address + section.virtual_size);
  }
  if (code_end_ <= code_begin_)
    return Err(ErrorCategory::kRuntime, "the executable has no code section");
  if (!s.dispatcher->InitializeFunctionTable(code_begin_, code_end_ - code_begin_,
                                             xex->GetBaseAddress(), xex->GetImageSize(),
                                             /*is_entrypoint=*/true))
    return Err(ErrorCategory::kRuntime, "the function table cannot be initialized");

  // Host functions the kernel allocated thunks for are found through the function table.
  vm_.SetHostResolver([this](uint32_t pc) -> HostFn {
    // Runs under the VM lock, so it must not take the bridge lock.
    PPCFunc* fn = state_->dispatcher->GetFunction(pc);
    return fn && EntrySlotIndex(fn) < 0 ? fn : nullptr;
  });

  // Imports: each thunk calls the real kernel or XAM export through a counting entry slot.
  for (const auto& library : xex->GetImportLibraries()) {
    const auto module_id = kernel::ModuleFromName(library.name);
    for (const auto& import : library.imports) {
      if (!import.thunk_address)
        continue;
      if (s.imports.size() == kImportSlots)
        return Err(ErrorCategory::kRuntime, "the import trampoline pool is full");
      BridgeImport b;
      b.thunk = import.thunk_address;
      b.ordinal = import.ordinal;
      b.library = library.name;
      const kernel::ExportEntry* e =
          module_id ? kernel::FindByOrdinal(*module_id, import.ordinal) : nullptr;
      b.name = e ? std::string(e->name) : std::format("{}@{:#x}", library.name, import.ordinal);
      b.fn = e ? e->fn : nullptr;
      const auto slot = static_cast<uint32_t>(s.imports.size());
      vm_.RegisterHostFunction(b.thunk, ImportSlot(slot));
      if (b.fn && b.thunk >= code_begin_ && b.thunk < code_end_)
        s.dispatcher->SetFunction(b.thunk, b.fn);
      s.imports.push_back(std::move(b));
    }
  }

  // Guest functions: the entry point first, then every .pdata function, then every other code
  // address the title names, while slots last.
  RegisterEntry(entry_point_);
  const uint32_t pdata = xex->GetExceptionDirectoryAddress();
  const uint32_t pdata_size = xex->GetExceptionDirectorySize();
  for (uint32_t off = 0; pdata && off + 8 <= pdata_size; off += 8) {
    const uint32_t begin = LoadBE32(s.base, pdata + off);
    if (begin >= code_begin_ && begin < code_end_)
      functions_.push_back(begin);
  }
  std::ranges::sort(functions_);
  functions_.erase(std::ranges::unique(functions_).begin(), functions_.end());
  for (uint32_t pc : functions_)
    RegisterEntry(pc);
  for (uint32_t pc : FindCodeAddresses(*xex))
    RegisterEntry(pc);
  return Ok();
}

std::vector<uint32_t> RuntimeBridge::FindCodeAddresses(const kernel::XEXModule& xex) const {
  // A kernel or XAM callback is a code address the title named: a .pdata start, a word in its data
  // (vtables, callback tables), or a lis + addi/ori pair in its code. However deep in a struct the
  // title later stores it, it is one of these, so registering them all up front leaves only
  // computed addresses to RegisterCodePointers. Addresses never called only cost a slot.
  const uint8_t* base = state_->base;
  const auto in_code = [this](uint32_t v) { return v >= code_begin_ && v < code_end_ && !(v & 3); };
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
    if (v < code_begin_ || v >= code_end_ || (v & 3))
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
    if (v >= code_begin_ && v < code_end_)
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

std::vector<BridgeImport> RuntimeBridge::Imports() const {
  std::vector<BridgeImport> out = state_->imports;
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
