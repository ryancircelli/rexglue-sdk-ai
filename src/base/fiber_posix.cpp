#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
// Darwin exposes ucontext only with a feature level set before <ucontext.h>.
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE  // keeps MAP_ANON visible under _XOPEN_SOURCE
#endif

#include <rex/platform.h>
#if REX_PLATFORM_LINUX || REX_PLATFORM_MAC

#include <rex/platform/thread.h>

#if defined(__APPLE__) && !REX_FIBER_USE_ARM64_ASM
#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // Darwin deprecates the ucontext API
#endif

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#if REX_FIBER_USE_ARM64_ASM

#if defined(__APPLE__)
#define REX_FIBER_ASM_VIS ".private_extern "
#define REX_FIBER_ASM_SYM(name) "_" #name
#else
#define REX_FIBER_ASM_VIS ".hidden "
#define REX_FIBER_ASM_SYM(name) #name
#endif

extern "C" void rex_fiber_switch_arm64(void* from_ctx, const void* to_ctx);
extern "C" void rex_fiber_trampoline_arm64();

// Zero-syscall AAPCS64 context switch. Preserves x19-x28, fp (x29), lr (x30), sp, and d8-d15.
// Never touches x18 (Apple Darwin platform register).
asm(
    ".text\n"
    ".p2align 2\n"
    REX_FIBER_ASM_VIS REX_FIBER_ASM_SYM(rex_fiber_switch_arm64) "\n"
    REX_FIBER_ASM_SYM(rex_fiber_switch_arm64) ":\n"
    "  stp x19, x20, [x0, #0x00]\n"
    "  stp x21, x22, [x0, #0x10]\n"
    "  stp x23, x24, [x0, #0x20]\n"
    "  stp x25, x26, [x0, #0x30]\n"
    "  stp x27, x28, [x0, #0x40]\n"
    "  stp x29, x30, [x0, #0x50]\n"
    "  mov x9, sp\n"
    "  str x9, [x0, #0x60]\n"
    "  stp d8,  d9,  [x0, #0x70]\n"
    "  stp d10, d11, [x0, #0x80]\n"
    "  stp d12, d13, [x0, #0x90]\n"
    "  stp d14, d15, [x0, #0xA0]\n"
    "  ldp x19, x20, [x1, #0x00]\n"
    "  ldp x21, x22, [x1, #0x10]\n"
    "  ldp x23, x24, [x1, #0x20]\n"
    "  ldp x25, x26, [x1, #0x30]\n"
    "  ldp x27, x28, [x1, #0x40]\n"
    "  ldp x29, x30, [x1, #0x50]\n"
    "  ldr x9, [x1, #0x60]\n"
    "  mov sp, x9\n"
    "  ldp d8,  d9,  [x1, #0x70]\n"
    "  ldp d10, d11, [x1, #0x80]\n"
    "  ldp d12, d13, [x1, #0x90]\n"
    "  ldp d14, d15, [x1, #0xA0]\n"
    "  ret\n"
    ".p2align 2\n"
    REX_FIBER_ASM_VIS REX_FIBER_ASM_SYM(rex_fiber_trampoline_arm64) "\n"
    REX_FIBER_ASM_SYM(rex_fiber_trampoline_arm64) ":\n"
    "  mov x29, #0\n"
    "  mov x30, #0\n"
    "  br  x19\n");

#undef REX_FIBER_ASM_VIS
#undef REX_FIBER_ASM_SYM

#endif  // REX_FIBER_USE_ARM64_ASM

namespace rex::platform {

namespace {
thread_local Fiber* g_current_fiber = nullptr;

size_t GetHostPageSize() {
  static const size_t kPage = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  return kPage;
}
}  // namespace

Fiber* Fiber::GetCurrent() {
  return g_current_fiber;
}

Fiber* Fiber::ConvertCurrentThread() {
  auto f = std::make_unique<Fiber>();
#if !REX_FIBER_USE_ARM64_ASM
  if (getcontext(&f->context_) == -1) {
    return nullptr;
  }
#endif
  f->is_thread_fiber_ = true;
  g_current_fiber = f.get();
  return f.release();
}

Fiber* Fiber::Create(size_t stack_size, void (*entry)(void*), void* arg) {
#if REX_FIBER_USE_ARM64_ASM
  static_assert(offsetof(Arm64Context, x19) == 0x00);
  static_assert(offsetof(Arm64Context, x21) == 0x10);
  static_assert(offsetof(Arm64Context, x23) == 0x20);
  static_assert(offsetof(Arm64Context, x25) == 0x30);
  static_assert(offsetof(Arm64Context, x27) == 0x40);
  static_assert(offsetof(Arm64Context, x29) == 0x50);
  static_assert(offsetof(Arm64Context, sp) == 0x60);
  static_assert(offsetof(Arm64Context, d8) == 0x70);
  static_assert(offsetof(Arm64Context, d10) == 0x80);
  static_assert(offsetof(Arm64Context, d12) == 0x90);
  static_assert(offsetof(Arm64Context, d14) == 0xA0);
  static_assert(sizeof(Arm64Context) == 0xB0);
#endif

  auto f = std::make_unique<Fiber>();
  f->entry_ = entry;
  f->arg_ = arg;
  // Guard page below the stack: an overflow faults instead of silently corrupting the heap.
  const size_t page = GetHostPageSize();
  stack_size = (std::max(stack_size, page) + page - 1) & ~(page - 1);
  void* mem =
      mmap(nullptr, stack_size + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (mem == MAP_FAILED) {
    return nullptr;
  }
  mprotect(mem, page, PROT_NONE);
  f->stack_ = mem;
  f->stack_size_ = stack_size + page;

#if REX_FIBER_USE_ARM64_ASM
  // Reserve a zeroed 16-byte root frame sentinel at the top of the stack so unwinders stop cleanly.
  uintptr_t stack_top =
      ((reinterpret_cast<uintptr_t>(mem) + page + stack_size) & ~uintptr_t{15}) - 16;
  std::memset(reinterpret_cast<void*>(stack_top), 0, 16);
  f->context_.x19 = reinterpret_cast<u64>(&Fiber::Trampoline);
  f->context_.x29 = 0;
  f->context_.x30 = reinterpret_cast<u64>(&rex_fiber_trampoline_arm64);
  f->context_.sp = static_cast<u64>(stack_top);
#else
  if (getcontext(&f->context_) == -1) {
    munmap(f->stack_, f->stack_size_);
    return nullptr;
  }
  f->context_.uc_stack.ss_sp = static_cast<u8*>(mem) + page;
  f->context_.uc_stack.ss_size = stack_size;
  f->context_.uc_link = nullptr;
  makecontext(&f->context_, &Fiber::Trampoline, 0);
#endif
  return f.release();
}

/*static*/ void Fiber::Trampoline() {
  Fiber* f = g_current_fiber;
  f->entry_(f->arg_);
}

void Fiber::SwitchTo(Fiber* target) {
  Fiber* from = g_current_fiber;
  if (from == target) [[unlikely]] {
    return;
  }
  g_current_fiber = target;
#if REX_FIBER_USE_ARM64_ASM
  rex_fiber_switch_arm64(&from->context_, &target->context_);
#else
  swapcontext(&from->context_, &target->context_);
#endif
}

void Fiber::Destroy() {
  if (is_thread_fiber_) {
    // Only clear the current fiber if it is this one (rexglue-sdk 6937495).
    if (g_current_fiber == this) {
      g_current_fiber = nullptr;
    }
  } else {
    assert(this != g_current_fiber && "Destroy called on the currently running fiber");
  }
  if (stack_) {
    munmap(stack_, stack_size_);
  }
  delete this;
}

}  // namespace rex::platform

#endif  // REX_PLATFORM_LINUX || REX_PLATFORM_MAC
