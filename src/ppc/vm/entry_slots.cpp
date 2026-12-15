/**
 * @file        ppc/vm/entry_slots.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// The entry slot block. Each slot loads its own address and jumps to a shared stub that turns the
// address into the slot number and tail calls rex_vm_entry_slot(ctx, base, slot). Nothing is
// generated at run time; the block is ordinary read-only code assembled with the library.

#include <rex/ppc/vm/vm.h>

#include <atomic>
#include <cstdint>

#define REX_VM_STR2(x) #x
#define REX_VM_STR(x) REX_VM_STR2(x)
#define REX_VM_SYM(name) REX_VM_STR(__USER_LABEL_PREFIX__) #name
#define REX_VM_SLOTS REX_VM_STR(0x22000)

// One global symbol opens the block; everything inside uses assembler-local labels, so the
// assembler resolves the adr/lea itself and Mach-O keeps the block one atom.
#if defined(__APPLE__)
#define REX_VM_HIDE ".private_extern "
#define REX_VM_L(name) "L" #name
#else
#define REX_VM_HIDE ".hidden "
#define REX_VM_L(name) ".L" #name
#endif

namespace {
std::atomic<rex::ppc::vm::EntrySlotHandler> g_handler{nullptr};
}  // namespace

extern "C" {
extern const uint8_t rex_vm_entry_block[];

__attribute__((visibility("hidden"))) void rex_vm_entry_slot(PPCContext& ctx, uint8_t* base,
                                                             uint32_t slot) {
  g_handler.load(std::memory_order_relaxed)(ctx, base, slot);
}
}

#if defined(__aarch64__)
inline constexpr uintptr_t kSlotBytes = 8;
inline constexpr uintptr_t kFirstSlot = 16;  // the shared stub comes first
// x16 and x17 are the intra-procedure-call scratch registers; x0 and x1 pass through untouched.
asm(".text\n"
    ".p2align 4\n"
    ".globl " REX_VM_SYM(rex_vm_entry_block) "\n"
    REX_VM_HIDE REX_VM_SYM(rex_vm_entry_block) "\n"
    REX_VM_SYM(rex_vm_entry_block) ":\n"
    "  adr x17, " REX_VM_L(rex_vm_slots) "\n"
    "  sub x16, x16, x17\n"
    "  lsr x2, x16, #3\n"
    "  b " REX_VM_SYM(rex_vm_entry_slot) "\n"
    REX_VM_L(rex_vm_slots) ":\n"
    ".rept " REX_VM_SLOTS "\n"
    "  adr x16, .\n"
    "  b " REX_VM_SYM(rex_vm_entry_block) "\n"
    ".endr\n");
#elif defined(__amd64__)
inline constexpr uintptr_t kSlotBytes = 16;
inline constexpr uintptr_t kFirstSlot = 32;  // the 21 byte stub, aligned
// rdi and rsi pass through; rax and r11 are scratch at a call boundary. lea leaves the slot
// address plus 7 in rax, which the shift drops.
asm(".text\n"
    ".p2align 4\n"
    ".globl " REX_VM_SYM(rex_vm_entry_block) "\n"
    REX_VM_HIDE REX_VM_SYM(rex_vm_entry_block) "\n"
    REX_VM_SYM(rex_vm_entry_block) ":\n"
    "  leaq " REX_VM_L(rex_vm_slots) "(%rip), %r11\n"
    "  subq %r11, %rax\n"
    "  shrq $4, %rax\n"
    "  movl %eax, %edx\n"
    "  jmp " REX_VM_SYM(rex_vm_entry_slot) "\n"
    ".p2align 4\n"
    REX_VM_L(rex_vm_slots) ":\n"
    ".rept " REX_VM_SLOTS "\n"
    "  leaq 0(%rip), %rax\n"
    "  jmp " REX_VM_SYM(rex_vm_entry_block) "\n"
    "  .p2align 4\n"
    ".endr\n");
#else
#error "rexppc-vm entry slots need an arm64 or x86-64 host"
#endif

namespace rex::ppc::vm {

static_assert(kEntrySlots == 0x22000, "REX_VM_SLOTS must match kEntrySlots");

void SetEntrySlotHandler(EntrySlotHandler handler) {
  g_handler.store(handler, std::memory_order_release);
}

HostFn EntrySlot(uint32_t i) {
  return reinterpret_cast<HostFn>(reinterpret_cast<uintptr_t>(rex_vm_entry_block) + kFirstSlot +
                                  uintptr_t{i} * kSlotBytes);
}

int32_t EntrySlotIndex(HostFn fn) {
  const uintptr_t off = reinterpret_cast<uintptr_t>(fn) -
                        reinterpret_cast<uintptr_t>(rex_vm_entry_block) - kFirstSlot;
  if (off >= uintptr_t{kEntrySlots} * kSlotBytes || off % kSlotBytes)
    return -1;
  return static_cast<int32_t>(off / kSlotBytes);
}

}  // namespace rex::ppc::vm
