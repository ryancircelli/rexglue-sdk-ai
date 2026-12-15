/**
 * @file        ppc/vm/vm.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Handlers follow the statements the recompiler emits for the same instruction, so VM and AOT
// code leave bit-identical register files. Register fields of a VmInsn hold VM slots: the GPR slot
// is the offset of the register in PPCContext / 8 (r3 is first), FPR, VR and CR use their number.

#include <rex/ppc/vm/vm.h>

#include <rex/chrono.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/platform/thread.h>
#include <rex/ppc/fpu.h>
#include <rex/ppc/mmio.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/ppc/vmx.h>

#include <sys/mman.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace rex::ppc::vm {

/**
 * State of one Vm::Call, passed to every handler. ret is a ring of the return points of the calls
 * the guest made through bl/bcctrl/bclrl: guest pc and the VmInsn that translates it. A return
 * whose target pc matches the top entry jumps straight there; any other return looks the pc up.
 */
struct VmThread {
  static constexpr uint32_t kRet = 64;
  struct Ret {
    uint32_t pc;
    const VmInsn* ip;
  };
  const std::atomic<bool>* stop = nullptr;
  uint32_t top = 0;
  Ret ret[kRet];

  explicit VmThread(const std::atomic<bool>* s) : stop(s) {
    std::memset(static_cast<void*>(ret), 0xFF, sizeof(ret));  // pc ~0 never matches
  }
  void Push(uint32_t pc, const VmInsn* ip) {
    top = (top + 1) & (kRet - 1);
    ret[top] = {pc, ip};
  }
  const VmInsn* Pop(uint32_t pc) {
    const Ret& r = ret[top];
    if (r.pc != pc)
      return nullptr;
    top = (top - 1) & (kRet - 1);
    return r.ip;
  }
};

namespace {

static_assert(offsetof(PPCContext, r3) == 0);
static_assert(offsetof(PPCContext, r0) == 8 && offsetof(PPCContext, r2) == 24);
static_assert(offsetof(PPCContext, r4) == 32 && offsetof(PPCContext, r31) == 31 * 8);
static_assert(offsetof(PPCContext, f31) - offsetof(PPCContext, f0) == 31 * 8);
static_assert(offsetof(PPCContext, v127) - offsetof(PPCContext, v0) == 127 * 16);
static_assert(offsetof(PPCContext, cr7) - offsetof(PPCContext, cr0) == 7 * 4);
static_assert(sizeof(PPCCRRegister) == 4);

constexpr size_t kArenaBytes = kArenaInsns * sizeof(VmInsn);

#define VM_INLINE __attribute__((always_inline)) inline
#define VM_HANDLER(name)                                                      \
  void name([[maybe_unused]] PPCContext* ctx, [[maybe_unused]] uint8_t* base, \
            [[maybe_unused]] const VmInsn* ip, [[maybe_unused]] uint64_t fwd, \
            [[maybe_unused]] VmThread* th, [[maybe_unused]] double ffwd)
#define VM_NEXT() [[clang::musttail]] return (ip + 1)->fn(ctx, base, ip + 1, fwd, th, ffwd)
// Next handler, forwarding v: the full 64 bit value just written to the GPR the decoder expects.
#define VM_NEXT_FWD(v) [[clang::musttail]] return (ip + 1)->fn(ctx, base, ip + 1, (v), th, ffwd)
// Next handler, forwarding v: the value just written to the FPR the decoder expects.
#define VM_NEXT_FFWD(v) [[clang::musttail]] return (ip + 1)->fn(ctx, base, ip + 1, fwd, th, (v))
#define VM_GOTO(t) [[clang::musttail]] return (t)->fn(ctx, base, (t), fwd, th, ffwd)
// A taken branch. Any loop has an edge back to the same or an earlier VmInsn, so checking only
// those edges stops every guest loop and costs nothing on straight-line code. Returning ends the
// handler chain; Vm::Call then throws the stop.
#define VM_BRANCH(t)                               \
  if ((t) <= ip && StopRequested(th)) [[unlikely]] \
    return;                                        \
  VM_GOTO(t)

VM_INLINE bool StopRequested(const VmThread* th) {
  return th->stop->load(std::memory_order_relaxed);
}

VM_INLINE PPCRegister& R(PPCContext* c, unsigned slot) {
  return reinterpret_cast<PPCRegister*>(c)[slot];
}
VM_INLINE PPCRegister& F(PPCContext* c, unsigned n) {
  return reinterpret_cast<PPCRegister*>(reinterpret_cast<uint8_t*>(c) +
                                        offsetof(PPCContext, f0))[n];
}
VM_INLINE PPCVRegister& V(PPCContext* c, unsigned n) {
  return reinterpret_cast<PPCVRegister*>(reinterpret_cast<uint8_t*>(c) +
                                         offsetof(PPCContext, v0))[n];
}
VM_INLINE PPCCRRegister& CR(PPCContext* c, unsigned n) {
  return (&c->cr0)[n];
}
/** CR bit i, 0 is cr0.lt. Each field holds lt, gt, eq, so as four bytes. */
VM_INLINE uint8_t& CRBit(PPCContext* c, unsigned i) {
  return reinterpret_cast<uint8_t*>(&c->cr0)[i];
}

constexpr uint8_t GprSlot(uint32_t n) {
  return static_cast<uint8_t>(n == 3 ? 0 : n < 3 ? n + 1 : n);
}

VM_INLINE int32_t Simm(const VmInsn* ip) {
  return static_cast<int32_t>(ip->imm);
}
/** The 16 bit immediate packed into rb and rc, read with one load. */
VM_INLINE uint16_t PackedU16(const VmInsn* ip) {
  uint16_t v;
  std::memcpy(&v, &ip->rb, sizeof(v));
  return v;
}
VM_INLINE int32_t Packed16(const VmInsn* ip) {
  return static_cast<int16_t>(PackedU16(ip));
}
static_assert(offsetof(VmInsn, rc) == offsetof(VmInsn, rb) + 1);
static_assert(std::endian::native == std::endian::little);

/** Operand fields a handler variant can take from fwd instead of the register file. */
enum Fw : unsigned { kFwNone, kFwRd, kFwRa, kFwRb, kFwRc };

template <unsigned Field>
VM_INLINE uint8_t FieldOf(const VmInsn* ip) {
  if constexpr (Field == kFwRd)
    return ip->rd;
  if constexpr (Field == kFwRa)
    return ip->ra;
  if constexpr (Field == kFwRb)
    return ip->rb;
  if constexpr (Field == kFwRc)
    return ip->rc;
}

/** The FPR named by Field: ffwd when the variant W takes that field from it, else PPCContext. */
template <unsigned W, unsigned Field>
VM_INLINE PPCRegister Fpr(PPCContext* ctx, const VmInsn* ip, double ffwd) {
  if constexpr (W == Field) {
    PPCRegister r;
    r.f64 = ffwd;
    return r;
  } else {
    return reinterpret_cast<PPCRegister*>(reinterpret_cast<uint8_t*>(ctx) +
                                          offsetof(PPCContext, f0))[FieldOf<Field>(ip)];
  }
}

/** The GPR named by Field: fwd when the variant W takes that field from it, else PPCContext. */
template <unsigned W, unsigned Field>
VM_INLINE PPCRegister Gpr(PPCContext* ctx, const VmInsn* ip, uint64_t fwd) {
  if constexpr (W == Field) {
    PPCRegister r;
    r.u64 = fwd;
    return r;
  } else {
    return reinterpret_cast<PPCRegister*>(ctx)[FieldOf<Field>(ip)];
  }
}
VM_INLINE const VmInsn* Rel(const VmInsn* ip) {
  return ip + Simm(ip);
}

/** True for the GPU and APU register blocks, which AOT code reaches through MMIO calls. */
VM_INLINE bool IsMmio(uint32_t ea) {
  return ea - MMIOBlockBase(MMIOBlock::kGPU) < 0x230000u && IsMMIOBlockAddress(ea);
}

// preserve_most keeps the caller's registers live across these cold calls, so the handlers that
// make them need no stack frame on their hot path.
template <typename T>
[[gnu::noinline, clang::preserve_most]] T MmioLoad(uint32_t ea) {
  constexpr size_t kBytes = sizeof(T);
  static_assert(kBytes == 1 || kBytes == 2 || kBytes == 4 || kBytes == 8);
  if constexpr (kBytes == 8)
    return static_cast<T>((uint64_t{MMIOLoad32(ea)} << 32) | MMIOLoad32(ea + 4));
  else if constexpr (kBytes == 4)
    return static_cast<T>(MMIOLoad32(ea));
  else if constexpr (kBytes == 2)
    return static_cast<T>(MMIOLoad16(ea));
  else
    return static_cast<T>(MMIOLoad8(ea));
}

template <typename T>
[[gnu::noinline, clang::preserve_most]] void MmioStore(uint32_t ea, T v) {
  if constexpr (sizeof(T) < 4)
    MMIONarrowStore(ea, sizeof(T));
  if constexpr (sizeof(T) == 4)
    MMIOStore32(ea, v);
  if constexpr (sizeof(T) == 8) {
    MMIOStore32(ea, static_cast<uint32_t>(v >> 32));
    MMIOStore32(ea + 4, static_cast<uint32_t>(v));
  }
}

/** Host address of a guest address, with the 0xE0000000 view offset AOT code adds. */
VM_INLINE uint8_t* Host(uint8_t* base, uint32_t ea) {
  return base + ea + rex::memory::detail::PhysicalHostOffset(ea);
}

/**
 * True outside the 4 MiB [0x7FC00000, 0x7FFFFFFF] window containing both GPU and APU MMIO blocks.
 * Compiles to lsr + cmp #0x1FF on arm64 and covers 100% of guest RAM (low heap, stack, 0x82xxxxxx
 * globals, and 0xA0/0xC0/0xE0 physical views).
 */
VM_INLINE bool IsNoMmio(uint32_t ea) {
  return (ea >> 22) != 0x1FFu;
}

/**
 * True when [ea, ea + bytes) has no MMIO and does not cross the 0xE0000000 physical offset
 * boundary or wrap 32-bit address space, so Host(base, ea) + k is valid for the entire span.
 */
VM_INLINE bool IsContiguousRam(uint32_t ea, uint64_t bytes) {
  const uint64_t end = uint64_t{ea} + bytes;
  if (end <= MMIOBlockBase(MMIOBlock::kGPU))
    return true;
  if (ea >= 0x80000000u && end <= 0xE0000000ull)
    return true;
  if (ea >= 0xE0000000u && end <= 0x100000000ull)
    return true;
  return false;
}
static_assert(MMIOBlockBase(MMIOBlock::kGPU) == 0x7FC80000u);
static_assert(MMIOBlockBase(MMIOBlock::kAPU) == 0x7FEA0000u);
static_assert((MMIOBlockBase(MMIOBlock::kGPU) >> 22) == 0x1FFu);
static_assert(((MMIOBlockBase(MMIOBlock::kAPU) + 0xFFFFu) >> 22) == 0x1FFu);
static_assert(rex::memory::detail::PhysicalHostOffset(0xDFFFFFFFu) == 0);

template <typename T>
[[gnu::noinline, clang::preserve_most]] T SlowLoad(uint8_t* base, uint32_t ea) {
  if (IsMmio(ea))
    return MmioLoad<T>(ea);
  T v;
  std::memcpy(&v, Host(base, ea), sizeof(T));
  if constexpr (sizeof(T) > 1)
    v = std::byteswap(v);
  return v;
}

template <typename T>
[[gnu::noinline, clang::preserve_most]] void SlowStore(uint8_t* base, uint32_t ea, T v) {
  if (IsMmio(ea)) {
    MmioStore<T>(ea, v);
    return;
  }
  if constexpr (sizeof(T) > 1)
    v = std::byteswap(v);
  std::memcpy(Host(base, ea), &v, sizeof(T));
}

template <typename T>
VM_INLINE T Load(uint8_t* base, uint32_t ea) {
  if (!IsNoMmio(ea)) [[unlikely]]
    return SlowLoad<T>(base, ea);
  T v;
  std::memcpy(&v, Host(base, ea), sizeof(T));
  if constexpr (sizeof(T) > 1)
    v = std::byteswap(v);
  return v;
}
template <typename T>
VM_INLINE void Store(uint8_t* base, uint32_t ea, T v) {
  if (!IsNoMmio(ea)) [[unlikely]] {
    SlowStore<T>(base, ea, v);
    return;
  }
  if constexpr (sizeof(T) > 1)
    v = std::byteswap(v);
  std::memcpy(Host(base, ea), &v, sizeof(T));
}

VM_INLINE size_t ReturnCacheIndex(uint32_t pc) {
  return ((pc >> 2) ^ (pc >> 14)) & (Vm::kReturnCacheSize - 1);
}

VM_INLINE const VmInsn* ArenaBase(const VmInsn* ip) {
  return reinterpret_cast<const VmInsn*>(reinterpret_cast<uintptr_t>(ip) & ~(kArenaBytes - 1));
}

VM_INLINE Vm* Owner(const VmInsn* ip) {
  return *reinterpret_cast<Vm* const*>(ArenaBase(ip));
}

/**
 * Resolves an indirect target through the direct mapped cache, translating on a miss. A slot is
 * one 64 bit word, guest pc high and arena index low, so threads never see a torn pair.
 */
VM_INLINE const VmInsn* ResolveIndirect(const VmInsn* ip, uint32_t pc) {
  Vm* vm = Owner(ip);
  std::atomic_ref<uint64_t> slot(vm->return_cache_[ReturnCacheIndex(pc)]);
  const uint64_t e = slot.load(std::memory_order_relaxed);
  if (static_cast<uint32_t>(e >> 32) == pc && static_cast<uint32_t>(e)) [[likely]] {
    return ArenaBase(ip) + static_cast<uint32_t>(e);
  }
  const VmInsn* t = vm->LookupIndirect(pc);
  slot.store(uint64_t{pc} << 32 | static_cast<uint32_t>(t - ArenaBase(ip)),
             std::memory_order_relaxed);
  return t;
}

/**
 * Packed descriptor for MSVC __savegprlr_N / __restgprlr_N millicode (all fields in 32 bits,
 * guaranteed non-zero because count >= 2):
 *   bits  0..4:  first GPR (14..30; GprSlot(k) == k for k >= 4)
 *   bits  5..9:  count (2..18, first + count <= 32)
 *   bits 10..20: signed disp0 / 8 (-1024..1023 -> -8192..+8184 bytes)
 *   bits 21..31: signed disp_lr / 4 (-1024..1023 -> -4096..+4092 bytes)
 */
constexpr uint32_t PackMillicodeDesc(uint32_t first, uint32_t count, int32_t disp0,
                                     int32_t disp_lr) {
  const uint32_t d0 = static_cast<uint32_t>(disp0 >> 3) & 0x7FFu;
  const uint32_t dl = static_cast<uint32_t>(disp_lr >> 2) & 0x7FFu;
  return (first & 0x1Fu) | ((count & 0x1Fu) << 5) | (d0 << 10) | (dl << 21);
}
VM_INLINE void UnpackMillicodeDesc(uint32_t desc, uint32_t& first, uint32_t& count, int32_t& disp0,
                                   int32_t& disp_lr) {
  first = desc & 0x1Fu;
  count = (desc >> 5) & 0x1Fu;
  disp0 = (static_cast<int32_t>((desc >> 10) << 21) >> 21) << 3;
  disp_lr = (static_cast<int32_t>(desc) >> 21) << 2;
}

/** Cold return-cache lookup + IndirectSlow fallback for frameless blr-ending superinstructions. */
[[gnu::noinline]] VM_HANDLER(ReturnCacheOrSlow);

#define VM_RETURN()                                                              \
  do {                                                                           \
    const uint32_t _target = static_cast<uint32_t>(ctx->lr) & ~3u;               \
    if (_target == kVmExitAddress) [[unlikely]]                                  \
      return;                                                                    \
    const VmInsn* _t = th->Pop(_target);                                         \
    if (!_t) [[unlikely]]                                                        \
      [[clang::musttail]] return ReturnCacheOrSlow(ctx, base, ip, fwd, th, ffwd);\
    VM_BRANCH(_t);                                                               \
  } while (0)

/** Cold slow-path helper for SaveGprLr / RestGprLr when the stack range is non-contiguous. */
template <bool IsStore>
[[gnu::noinline]] void MillicodeSlowBody(PPCContext* ctx, uint8_t* base, uint32_t desc) {
  uint32_t first, count;
  int32_t disp0, disp_lr;
  UnpackMillicodeDesc(desc, first, count, disp0, disp_lr);
  const uint32_t r1 = R(ctx, GprSlot(1)).u32;
  for (uint32_t k = 0; k < count; ++k) {
    const uint32_t ea = r1 + static_cast<uint32_t>(disp0 + static_cast<int32_t>(k * 8));
    if constexpr (IsStore)
      Store<uint64_t>(base, ea, R(ctx, first + k).u64);
    else
      R(ctx, first + k).u64 = Load<uint64_t>(base, ea);
  }
  const uint32_t lr_ea = r1 + static_cast<uint32_t>(disp_lr);
  if constexpr (IsStore) {
    Store<uint32_t>(base, lr_ea, R(ctx, GprSlot(12)).u32);
  } else {
    const uint64_t v = Load<uint32_t>(base, lr_ea);
    R(ctx, GprSlot(12)).u64 = v;
    ctx->lr = v;
  }
}

template <bool IsStore>
VM_INLINE bool TryRunMillicodeFast(PPCContext* ctx, uint8_t* base, uint32_t desc) {
  uint32_t first, count;
  int32_t disp0, disp_lr;
  UnpackMillicodeDesc(desc, first, count, disp0, disp_lr);
  const uint32_t r1 = R(ctx, GprSlot(1)).u32;
  const int32_t min_d = disp0 < disp_lr ? disp0 : disp_lr;
  const int32_t end_g = disp0 + static_cast<int32_t>(count * 8);
  const int32_t end_l = disp_lr + 4;
  const int32_t max_e = end_g > end_l ? end_g : end_l;
  const uint32_t lo_ea = r1 + static_cast<uint32_t>(min_d);
  const uint32_t span = static_cast<uint32_t>(max_e - min_d);
  if (!IsContiguousRam(lo_ea, span)) [[unlikely]]
    return false;
  uint8_t* p_lo = Host(base, lo_ea);
  uint8_t* p_g = p_lo + (disp0 - min_d);
  uint8_t* p_l = p_lo + (disp_lr - min_d);
  PPCRegister* regs = &R(ctx, first);
  if constexpr (IsStore) {
    uint32_t k = 0;
#if defined(__aarch64__)
    for (; k + 2 <= count; k += 2) {
      const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(&regs[k]));
      vst1q_u8(p_g + k * 8, vrev64q_u8(v));
    }
#endif
    for (; k < count; ++k) {
      const uint64_t be = std::byteswap(regs[k].u64);
      std::memcpy(p_g + k * 8, &be, 8);
    }
    const uint32_t be_lr = std::byteswap(R(ctx, GprSlot(12)).u32);
    std::memcpy(p_l, &be_lr, 4);
  } else {
    uint32_t k = 0;
#if defined(__aarch64__)
    for (; k + 2 <= count; k += 2) {
      const uint8x16_t v = vld1q_u8(p_g + k * 8);
      vst1q_u8(reinterpret_cast<uint8_t*>(&regs[k]), vrev64q_u8(v));
    }
#endif
    for (; k < count; ++k) {
      uint64_t raw;
      std::memcpy(&raw, p_g + k * 8, 8);
      regs[k].u64 = std::byteswap(raw);
    }
    uint32_t raw_lr;
    std::memcpy(&raw_lr, p_l, 4);
    const uint64_t v = std::byteswap(raw_lr);
    R(ctx, GprSlot(12)).u64 = v;
    ctx->lr = v;
  }
  return true;
}

VM_HANDLER(ExitStub);

[[gnu::noinline]] VM_HANDLER(SaveGprLrRetSlow) {
  MillicodeSlowBody<true>(ctx, base, ip->imm);
  VM_RETURN();
}

/** __savegprlr_N: std rFirst..r31, d0..(r1) ; stw r12, d_lr(r1) ; blr. */
VM_HANDLER(SaveGprLrRet) {
  if (!TryRunMillicodeFast<true>(ctx, base, ip->imm)) [[unlikely]]
    [[clang::musttail]] return SaveGprLrRetSlow(ctx, base, ip, fwd, th, ffwd);
  VM_RETURN();
}

[[gnu::noinline]] VM_HANDLER(RestGprLrRetSlow) {
  MillicodeSlowBody<false>(ctx, base, ip->imm);
  VM_RETURN();
}

/** __restgprlr_N: ld rFirst..r31, d0..(r1) ; lwz r12, d_lr(r1) ; mtlr r12 ; blr. */
VM_HANDLER(RestGprLrRet) {
  const uint32_t desc = ip->imm;
  if (desc == 0) [[unlikely]]
    [[clang::musttail]] return ExitStub(ctx, base, ip, fwd, th, ffwd);
  if (!TryRunMillicodeFast<false>(ctx, base, desc)) [[unlikely]]
    [[clang::musttail]] return RestGprLrRetSlow(ctx, base, ip, fwd, th, ffwd);
  VM_RETURN();
}

/** Guest pc an exit stub leaves for, packed into its four register bytes. */
VM_INLINE uint32_t StubTarget(const VmInsn* ip) {
  return uint32_t{ip->rd} | uint32_t{ip->ra} << 8 | uint32_t{ip->rb} << 16 | uint32_t{ip->rc} << 24;
}

// ---------------------------------------------------------------------------------------------
// Control

VM_HANDLER(Nop) {
  VM_NEXT();
}

VM_HANDLER(Jump) {
  const VmInsn* t = Rel(ip);
  VM_BRANCH(t);
}

/** Sets LR to imm without branching; used before an inlined leaf function body. */
VM_HANDLER(SetLr) {
  ctx->lr = ip->imm;
  VM_NEXT();
}

/**
 * Leaves the region for the guest pc in the register bytes, then links itself into a direct Jump.
 * imm is 0 until linked, so a thread that sees the new fn before the new imm jumps to itself and
 * reloads both, instead of jumping to a stale offset.
 */
VM_HANDLER(ExitStub) {
  Vm* vm = Owner(ip);
  const VmInsn* t = vm->LookupLink(StubTarget(ip));
  auto* self = const_cast<VmInsn*>(ip);
  if (t->fn == &RestGprLrRet && !vm->options().count_insns) {
    // Patch tail-call `b __restgprlr_N` directly into RestGprLrRet (lock-free via imm != 0).
    std::atomic_ref<uint32_t>(self->imm).store(t->imm, std::memory_order_relaxed);
    std::atomic_ref<HandlerFn>(self->fn).store(&RestGprLrRet, std::memory_order_release);
    [[clang::musttail]] return RestGprLrRet(ctx, base, ip, fwd, th, ffwd);
  }
  std::atomic_ref<uint32_t>(self->imm).store(static_cast<uint32_t>(static_cast<int32_t>(t - ip)),
                                             std::memory_order_relaxed);
  std::atomic_ref<HandlerFn>(self->fn).store(&Jump, std::memory_order_release);
  VM_BRANCH(t);
}

/** Counts guest instructions when VmOptions::count_insns is set: imm guest instructions follow. */
VM_HANDLER(Count) {
  Owner(ip)->executed_.fetch_add(ip->imm, std::memory_order_relaxed);
  VM_NEXT();
}

VM_HANDLER(Fault) {
  Owner(ip)->OnFault(ip->imm, Load<uint32_t>(base, ip->imm));
}

/** tw/twi/td/tdi. rd TO, ra slot, rb slot, rc 1 for the immediate form, imm the immediate. */
template <bool Dword>
VM_HANDLER(TrapIf) {
  const PPCRegister a = R(ctx, ip->ra);
  const int64_t sa = Dword ? a.s64 : a.s32;
  const uint64_t ua = Dword ? a.u64 : a.u32;
  int64_t sb;
  uint64_t ub;
  if (ip->rc) {
    sb = Simm(ip);
    ub = Dword ? static_cast<uint64_t>(sb) : static_cast<uint32_t>(sb);
  } else {
    const PPCRegister b = R(ctx, ip->rb);
    sb = Dword ? b.s64 : b.s32;
    ub = Dword ? b.u64 : b.u32;
  }
  const uint32_t to = ip->rd;
  if (((to & 0x10) && sa < sb) || ((to & 0x08) && sa > sb) || ((to & 0x04) && sa == sb) ||
      ((to & 0x02) && ua < ub) || ((to & 0x01) && ua > ub))
    rex::ppc::Trap(*ctx, base, 0);
  VM_NEXT();
}

/** twi 31,r0,imm: the unconditional trap with a service code. */
VM_HANDLER(TrapAlways) {
  rex::ppc::Trap(*ctx, base, static_cast<uint16_t>(ip->imm));
  VM_NEXT();
}

/** bl to guest code (wide record): ip holds return pc, ip+1 holds relative target once linked. */
VM_HANDLER(CallDirectStub);
VM_HANDLER(MflrCallDirectStub);

template <bool WithMflr>
[[gnu::noinline]] VM_HANDLER(SaveGprLrInlineSlow) {
  MillicodeSlowBody<true>(ctx, base, (ip + 1)->imm);
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/** Inlined `bl __savegprlr_N` (or `mflr r12 ; bl __savegprlr_N`): saves GPRs+r12 without call/ret. */
template <bool WithMflr>
VM_HANDLER(SaveGprLrInline) {
  const uint32_t desc = (ip + 1)->imm;
  if (desc == 0) [[unlikely]] {
    if constexpr (WithMflr)
      [[clang::musttail]] return MflrCallDirectStub(ctx, base, ip, fwd, th, ffwd);
    else
      [[clang::musttail]] return CallDirectStub(ctx, base, ip, fwd, th, ffwd);
  }
  if constexpr (WithMflr)
    R(ctx, GprSlot(12)).u64 = ctx->lr;
  ctx->lr = ip->imm;
  if (!TryRunMillicodeFast<true>(ctx, base, desc)) [[unlikely]]
    [[clang::musttail]] return SaveGprLrInlineSlow<WithMflr>(ctx, base, ip, fwd, th, ffwd);
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

VM_HANDLER(CallDirect) {
  const int32_t rel = Simm(ip + 1);
  if (rel == 0) [[unlikely]]
    [[clang::musttail]] return CallDirectStub(ctx, base, ip, fwd, th, ffwd);
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  const VmInsn* t = (ip + 1) + rel;
  VM_BRANCH(t);
}

/** First execution of a cross-region bl: resolves and links ip+1, then patches ip to CallDirect. */
[[gnu::noinline]] VM_HANDLER(CallDirectStub) {
  Vm* vm = Owner(ip);
  const VmInsn* t = vm->LookupLink(StubTarget(ip + 1));
  auto* next = const_cast<VmInsn*>(ip + 1);
  if (t->fn == &SaveGprLrRet && !vm->options().count_insns) {
    // Inline __savegprlr_N directly into the call site (lock-free via (ip+1)->imm != 0).
    std::atomic_ref<uint32_t>(next->imm).store(t->imm, std::memory_order_relaxed);
    std::atomic_ref<HandlerFn>(const_cast<VmInsn*>(ip)->fn)
        .store(&SaveGprLrInline<false>, std::memory_order_release);
    ctx->lr = ip->imm;
    if (!TryRunMillicodeFast<true>(ctx, base, t->imm))
      MillicodeSlowBody<true>(ctx, base, t->imm);
    [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
  }
  std::atomic_ref<uint32_t>(next->imm).store(
      static_cast<uint32_t>(static_cast<int32_t>(t - (ip + 1))), std::memory_order_relaxed);
  std::atomic_ref<HandlerFn>(const_cast<VmInsn*>(ip)->fn)
      .store(&CallDirect, std::memory_order_release);
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  VM_BRANCH(t);
}

/** mflr rD ; bl target (wide record): rd=rD, imm=return_pc. Auto-inlines __savegprlr_N on link! */
VM_HANDLER(MflrCallDirectStub);

VM_HANDLER(MflrCallDirect) {
  const int32_t rel = Simm(ip + 1);
  if (rel == 0) [[unlikely]]
    [[clang::musttail]] return MflrCallDirectStub(ctx, base, ip, fwd, th, ffwd);
  R(ctx, ip->rd).u64 = ctx->lr;
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  const VmInsn* t = (ip + 1) + rel;
  VM_BRANCH(t);
}

[[gnu::noinline]] VM_HANDLER(MflrCallDirectStub) {
  Vm* vm = Owner(ip);
  const VmInsn* t = vm->LookupLink(StubTarget(ip + 1));
  auto* next = const_cast<VmInsn*>(ip + 1);
  if (t->fn == &SaveGprLrRet && ip->rd == GprSlot(12) && !vm->options().count_insns) {
    std::atomic_ref<uint32_t>(next->imm).store(t->imm, std::memory_order_relaxed);
    std::atomic_ref<HandlerFn>(const_cast<VmInsn*>(ip)->fn)
        .store(&SaveGprLrInline<true>, std::memory_order_release);
    R(ctx, GprSlot(12)).u64 = ctx->lr;
    ctx->lr = ip->imm;
    if (!TryRunMillicodeFast<true>(ctx, base, t->imm))
      MillicodeSlowBody<true>(ctx, base, t->imm);
    [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
  }
  std::atomic_ref<uint32_t>(next->imm).store(
      static_cast<uint32_t>(static_cast<int32_t>(t - (ip + 1))), std::memory_order_relaxed);
  std::atomic_ref<HandlerFn>(const_cast<VmInsn*>(ip)->fn)
      .store(&MflrCallDirect, std::memory_order_release);
  R(ctx, ip->rd).u64 = ctx->lr;
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  VM_BRANCH(t);
}

/** mr rD0, rS0 ; bl target (wide record): uses unused rd/ra of CallDirect. */
template <unsigned W>
VM_HANDLER(CallDirectMr1Stub);

template <unsigned W>
VM_HANDLER(CallDirectMr1) {
  const int32_t rel = Simm(ip + 1);
  if (rel == 0) [[unlikely]]
    [[clang::musttail]] return CallDirectMr1Stub<W>(ctx, base, ip, fwd, th, ffwd);
  R(ctx, ip->rd).u64 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  const VmInsn* t = (ip + 1) + rel;
  VM_BRANCH(t);
}

template <unsigned W>
[[gnu::noinline]] VM_HANDLER(CallDirectMr1Stub) {
  Vm* vm = Owner(ip);
  const VmInsn* t = vm->LookupLink(StubTarget(ip + 1));
  auto* next = const_cast<VmInsn*>(ip + 1);
  std::atomic_ref<uint32_t>(next->imm).store(
      static_cast<uint32_t>(static_cast<int32_t>(t - (ip + 1))), std::memory_order_relaxed);
  std::atomic_ref<HandlerFn>(const_cast<VmInsn*>(ip)->fn)
      .store(&CallDirectMr1<W>, std::memory_order_release);
  R(ctx, ip->rd).u64 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  VM_BRANCH(t);
}

/** mr rD0, rS0 ; mr rD1, rS1 ; bl target (wide record): uses all 4 unused bytes of CallDirect. */
template <unsigned W>
VM_HANDLER(CallDirectMr2Stub);

template <unsigned W>
VM_HANDLER(CallDirectMr2) {
  const int32_t rel = Simm(ip + 1);
  if (rel == 0) [[unlikely]]
    [[clang::musttail]] return CallDirectMr2Stub<W>(ctx, base, ip, fwd, th, ffwd);
  const uint64_t v0 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  R(ctx, ip->rd).u64 = v0;
  const uint64_t v1 = ip->rc == ip->rd ? v0 : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  R(ctx, ip->rb).u64 = v1;
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  const VmInsn* t = (ip + 1) + rel;
  VM_BRANCH(t);
}

template <unsigned W>
[[gnu::noinline]] VM_HANDLER(CallDirectMr2Stub) {
  Vm* vm = Owner(ip);
  const VmInsn* t = vm->LookupLink(StubTarget(ip + 1));
  auto* next = const_cast<VmInsn*>(ip + 1);
  std::atomic_ref<uint32_t>(next->imm).store(
      static_cast<uint32_t>(static_cast<int32_t>(t - (ip + 1))), std::memory_order_relaxed);
  std::atomic_ref<HandlerFn>(const_cast<VmInsn*>(ip)->fn)
      .store(&CallDirectMr2<W>, std::memory_order_release);
  const uint64_t v0 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  R(ctx, ip->rd).u64 = v0;
  const uint64_t v1 = ip->rc == ip->rd ? v0 : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  R(ctx, ip->rb).u64 = v1;
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  VM_BRANCH(t);
}

/** bl to host code: rb|rc host index, imm return address. */
VM_HANDLER(HostCall) {
  ctx->lr = ip->imm;
  Owner(ip)->host_fns_[PackedU16(ip)](*ctx, base);
  VM_NEXT();
}

/** mr rD, rS ; bl host_fn: rd=rD, ra=rS, rb|rc host index, imm return address. */
template <unsigned W>
VM_HANDLER(HostCallMr1) {
  R(ctx, ip->rd).u64 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  ctx->lr = ip->imm;
  Owner(ip)->host_fns_[PackedU16(ip)](*ctx, base);
  VM_NEXT();
}

VM_INLINE bool TestBo(PPCContext* ctx, uint32_t bo, uint32_t bi) {
  if (!(bo & 0x04)) {
    --ctx->ctr.u64;
    if ((ctx->ctr.u32 != 0) == bool(bo & 0x02))
      return false;
  }
  if (!(bo & 0x10)) {
    if (CRBit(ctx, bi) != ((bo >> 3) & 1))
      return false;
  }
  return true;
}

enum class Src { kLr, kCtr };

/** Region entry for host code: call it, then return to LR. */
VM_HANDLER(HostThunk) {
  Owner(ip)->host_fns_[ip->imm](*ctx, base);
  const uint32_t target = static_cast<uint32_t>(ctx->lr) & ~3u;
  if (target == kVmExitAddress)
    return;
  const VmInsn* t = th->Pop(target);
  if (!t)
    t = ResolveIndirect(ip, target);
  VM_BRANCH(t);
}

/** Cold path for Indirect on return-stack and return-cache miss. Keeps Indirect frameless. */
template <Src S, bool Link>
[[gnu::noinline]] VM_HANDLER(IndirectSlow) {
  const uint32_t target = (S == Src::kLr ? static_cast<uint32_t>(ctx->lr) : ctx->ctr.u32) & ~3u;
  if constexpr (Link) {
    ctx->lr = ip->imm;
    th->Push(ip->imm, ip + 1);
  }
  Vm* vm = Owner(ip);
  const VmInsn* t = vm->LookupIndirect(target);
  std::atomic_ref<uint64_t> slot(vm->return_cache_[ReturnCacheIndex(target)]);
  slot.store(uint64_t{target} << 32 | static_cast<uint32_t>(t - ArenaBase(ip)),
             std::memory_order_relaxed);
  VM_BRANCH(t);
}

[[gnu::noinline]] VM_HANDLER(ReturnCacheOrSlow) {
  const uint32_t target = static_cast<uint32_t>(ctx->lr) & ~3u;
  Vm* vm = Owner(ip);
  const uint64_t e = std::atomic_ref<uint64_t>(vm->return_cache_[ReturnCacheIndex(target)])
                         .load(std::memory_order_relaxed);
  if (static_cast<uint32_t>(e >> 32) == target && static_cast<uint32_t>(e)) [[likely]] {
    const VmInsn* t = ArenaBase(ip) + static_cast<uint32_t>(e);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return IndirectSlow<Src::kLr, false>(ctx, base, ip, fwd, th, ffwd);
}

/** bclr and bcctr. ra BI, rb BO, imm return address for the link forms. */
template <Src S, bool Link, bool Cond>
VM_HANDLER(Indirect) {
  if constexpr (Cond) {
    if (!TestBo(ctx, ip->rb, ip->ra)) {
      VM_NEXT();
    }
  }
  const uint32_t target = (S == Src::kLr ? static_cast<uint32_t>(ctx->lr) : ctx->ctr.u32) & ~3u;
  if (target == kVmExitAddress) [[unlikely]] {
    if constexpr (Link)
      ctx->lr = ip->imm;
    return;
  }
  const VmInsn* t = nullptr;
  if constexpr (S == Src::kLr && !Link)
    t = th->Pop(target);
  if (!t) {
    Vm* vm = Owner(ip);
    const uint64_t e =
        std::atomic_ref<uint64_t>(vm->return_cache_[ReturnCacheIndex(target)])
            .load(std::memory_order_relaxed);
    if (static_cast<uint32_t>(e >> 32) == target && static_cast<uint32_t>(e)) [[likely]] {
      t = ArenaBase(ip) + static_cast<uint32_t>(e);
    } else {
      [[clang::musttail]] return IndirectSlow<S, Link>(ctx, base, ip, fwd, th, ffwd);
    }
  }
  if constexpr (Link) {
    ctx->lr = ip->imm;
    th->Push(ip->imm, ip + 1);
  }
  VM_BRANCH(t);
}

/**
 * 2-slot polymorphic inline cache (PIC) for unconditional bctr, bctrl, blrl (wide 2-record):
 * ip+1 holds two 64-bit slots {target_pc << 32 | arena_idx}, initialized to kPicEmpty so an
 * aligned target (target & ~3u) never matches an empty slot.
 */
constexpr uint64_t kPicEmpty = 0xFFFFFFFF00000000ull;

template <Src S, bool Link>
[[gnu::noinline]] VM_HANDLER(IndirectPicSlow) {
  const uint32_t target = (S == Src::kLr ? static_cast<uint32_t>(ctx->lr) : ctx->ctr.u32) & ~3u;
  if (target == kVmExitAddress) [[unlikely]] {
    if constexpr (Link)
      ctx->lr = ip->imm;
    return;
  }
  if constexpr (Link) {
    ctx->lr = ip->imm;
    th->Push(ip->imm, ip + 2);
  }
  Vm* vm = Owner(ip);
  std::atomic_ref<uint64_t> rc_slot(vm->return_cache_[ReturnCacheIndex(target)]);
  const uint64_t e = rc_slot.load(std::memory_order_relaxed);
  const VmInsn* t;
  uint64_t entry;
  if (static_cast<uint32_t>(e >> 32) == target && static_cast<uint32_t>(e)) [[likely]] {
    t = ArenaBase(ip) + static_cast<uint32_t>(e);
    entry = e;
  } else {
    t = vm->LookupIndirect(target);
    entry = (uint64_t{target} << 32) | static_cast<uint32_t>(t - ArenaBase(ip));
    rc_slot.store(entry, std::memory_order_relaxed);
  }
  auto* pic = reinterpret_cast<uint64_t*>(const_cast<VmInsn*>(ip + 1));
  std::atomic_ref<uint64_t> s0(pic[0]);
  std::atomic_ref<uint64_t> s1(pic[1]);
  if (s0.load(std::memory_order_relaxed) == kPicEmpty)
    s0.store(entry, std::memory_order_relaxed);
  else
    s1.store(entry, std::memory_order_relaxed);
  VM_BRANCH(t);
}

template <Src S, bool Link>
VM_HANDLER(IndirectPic) {
  const uint32_t target = (S == Src::kLr ? static_cast<uint32_t>(ctx->lr) : ctx->ctr.u32) & ~3u;
  auto* pic = reinterpret_cast<uint64_t*>(const_cast<VmInsn*>(ip + 1));
  const uint64_t e0 = std::atomic_ref<uint64_t>(pic[0]).load(std::memory_order_relaxed);
  uint32_t idx;
  if (static_cast<uint32_t>(e0 >> 32) == target) [[likely]] {
    idx = static_cast<uint32_t>(e0);
  } else {
    const uint64_t e1 = std::atomic_ref<uint64_t>(pic[1]).load(std::memory_order_relaxed);
    if (static_cast<uint32_t>(e1 >> 32) == target) [[likely]] {
      idx = static_cast<uint32_t>(e1);
    } else {
      [[clang::musttail]] return IndirectPicSlow<S, Link>(ctx, base, ip, fwd, th, ffwd);
    }
  }
  if constexpr (Link) {
    ctx->lr = ip->imm;
    th->Push(ip->imm, ip + 2);
  }
  const VmInsn* t = ArenaBase(ip) + idx;
  VM_BRANCH(t);
}

/** Fused mtctr rS ; bctr / bctrl with 2-slot inline PIC (wide 2-record): ra=rS, imm=return_pc. */
template <bool Link, unsigned W>
VM_HANDLER(MtctrPic) {
  const uint64_t v = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  ctx->ctr.u64 = v;
  const uint32_t target = static_cast<uint32_t>(v) & ~3u;
  auto* pic = reinterpret_cast<uint64_t*>(const_cast<VmInsn*>(ip + 1));
  const uint64_t e0 = std::atomic_ref<uint64_t>(pic[0]).load(std::memory_order_relaxed);
  uint32_t idx;
  if (static_cast<uint32_t>(e0 >> 32) == target) [[likely]] {
    idx = static_cast<uint32_t>(e0);
  } else {
    const uint64_t e1 = std::atomic_ref<uint64_t>(pic[1]).load(std::memory_order_relaxed);
    if (static_cast<uint32_t>(e1 >> 32) == target) [[likely]] {
      idx = static_cast<uint32_t>(e1);
    } else {
      [[clang::musttail]] return IndirectPicSlow<Src::kCtr, Link>(ctx, base, ip, fwd, th, ffwd);
    }
  }
  if constexpr (Link) {
    ctx->lr = ip->imm;
    th->Push(ip->imm, ip + 2);
  }
  const VmInsn* t = ArenaBase(ip) + idx;
  VM_BRANCH(t);
}

/** bc with a CR bit only. ra BI. */
template <bool Sense>
VM_HANDLER(BranchCond) {
  if (CRBit(ctx, ip->ra) == Sense) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

template <bool NonZero>
VM_HANDLER(BranchCtr) {
  --ctx->ctr.u64;
  if ((ctx->ctr.u32 != 0) == NonZero) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

VM_HANDLER(BranchGeneric) {
  if (TestBo(ctx, ip->rb, ip->ra)) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

// ---------------------------------------------------------------------------------------------
// Integer

/** The sign extended 32 bit immediate as a 64 bit addend. */
VM_INLINE uint64_t Simm64(const VmInsn* ip) {
  return static_cast<uint64_t>(int64_t{Simm(ip)});
}

VM_HANDLER(Li) {
  const uint64_t v = Simm64(ip);
  R(ctx, ip->rd).u64 = v;
  VM_NEXT_FWD(v);
}
template <unsigned W>
VM_HANDLER(Addi) {
  const uint64_t v = Gpr<W, kFwRa>(ctx, ip, fwd).u64 + Simm64(ip);
  R(ctx, ip->rd).u64 = v;
  VM_NEXT_FWD(v);
}
VM_HANDLER(Addic) {
  const PPCRegister a = R(ctx, ip->ra);
  ctx->xer.ca = a.u32 > ~ip->imm;
  const uint64_t v = a.u64 + Simm64(ip);
  R(ctx, ip->rd).u64 = v;
  VM_NEXT_FWD(v);
}
VM_HANDLER(AddicRc) {
  const PPCRegister a = R(ctx, ip->ra);
  ctx->xer.ca = a.u32 > ~ip->imm;
  const uint64_t v = a.u64 + Simm64(ip);
  R(ctx, ip->rd).u64 = v;
  ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}
template <unsigned W>
VM_HANDLER(Mulli) {
  const uint64_t v = Gpr<W, kFwRa>(ctx, ip, fwd).u64 * Simm64(ip);
  R(ctx, ip->rd).u64 = v;
  VM_NEXT_FWD(v);
}

enum class ImmOp { kOr, kXor, kAnd };
template <ImmOp Op, unsigned W>
VM_HANDLER(LogicImm) {
  const uint64_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  uint64_t v = 0;
  if constexpr (Op == ImmOp::kOr)
    v = a | ip->imm;
  if constexpr (Op == ImmOp::kXor)
    v = a ^ ip->imm;
  if constexpr (Op == ImmOp::kAnd)
    v = a & ip->imm;
  R(ctx, ip->rd).u64 = v;
  if constexpr (Op == ImmOp::kAnd)
    ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}

enum class Alu {
  kAdd,
  kSubf,
  kNeg,
  kMullw,
  kMulhw,
  kMulhwu,
  kDivw,
  kDivwu,
  kAnd,
  kAndc,
  kOr,
  kNor,
  kXor,
  kSlw,
  kSrw,
  kSraw,
  kExtsh,
  kExtsb,
  kExtsw,
  kCntlzw,
  kAddc,
  kAdde,
  kAddze,
  kAddme,
  kSubfc,
  kSubfe,
  kSubfze,
  kSubfme,
  kMulld,
  kMulhd,
  kMulhdu,
  kDivd,
  kDivdu,
  kNand,
  kEqv,
  kOrc,
  kSld,
  kSrd,
  kSrad,
  kCntlzd
};

template <Alu Op, bool Rc, unsigned W>
VM_HANDLER(AluX) {
  PPCRegister d;
  const PPCRegister a = Gpr<W, kFwRa>(ctx, ip, fwd);
  const PPCRegister b = Gpr<W, kFwRb>(ctx, ip, fwd);
  if constexpr (Op == Alu::kAdd)
    d.u64 = a.u64 + b.u64;
  if constexpr (Op == Alu::kSubf)
    d.u64 = b.u64 - a.u64;
  if constexpr (Op == Alu::kNeg)
    d.s64 = static_cast<int64_t>(-a.u64);
  if constexpr (Op == Alu::kMullw)
    d.s64 = static_cast<int64_t>(a.s32) * static_cast<int64_t>(b.s32);
  if constexpr (Op == Alu::kMulhw)
    d.s64 = (static_cast<int64_t>(a.s32) * static_cast<int64_t>(b.s32)) >> 32;
  if constexpr (Op == Alu::kMulhwu)
    d.u64 = (static_cast<uint64_t>(a.u32) * static_cast<uint64_t>(b.u32)) >> 32;
  if constexpr (Op == Alu::kDivw)
    d.u64 =
        static_cast<uint32_t>((b.s32 && !(a.s32 == INT32_MIN && b.s32 == -1)) ? a.s32 / b.s32 : 0);
  if constexpr (Op == Alu::kDivwu)
    d.u64 = static_cast<uint32_t>(b.u32 ? a.u32 / b.u32 : 0);
  if constexpr (Op == Alu::kAnd)
    d.u64 = a.u64 & b.u64;
  if constexpr (Op == Alu::kAndc)
    d.u64 = a.u64 & ~b.u64;
  if constexpr (Op == Alu::kOr)
    d.u64 = a.u64 | b.u64;
  if constexpr (Op == Alu::kNor)
    d.u64 = ~(a.u64 | b.u64);
  if constexpr (Op == Alu::kXor)
    d.u64 = a.u64 ^ b.u64;
  if constexpr (Op == Alu::kSlw)
    d.u64 = b.u8 & 0x20 ? 0 : (a.u32 << (b.u8 & 0x3F));
  if constexpr (Op == Alu::kSrw)
    d.u64 = b.u8 & 0x20 ? 0 : (a.u32 >> (b.u8 & 0x3F));
  if constexpr (Op == Alu::kSraw) {
    uint32_t sh = b.u32 & 0x3F;
    if (sh > 0x1F)
      sh = 0x1F;
    ctx->xer.ca = (a.s32 < 0) & (((a.s32 >> sh) << sh) != a.s32);
    d.s64 = a.s32 >> sh;
    if (b.u8 & 0x20)
      ctx->xer.ca = a.s32 < 0;
  }
  if constexpr (Op == Alu::kExtsh)
    d.s64 = a.s16;
  if constexpr (Op == Alu::kExtsb)
    d.s64 = a.s8;
  if constexpr (Op == Alu::kExtsw)
    d.s64 = a.s32;
  if constexpr (Op == Alu::kCntlzw)
    d.u64 = a.u32 == 0 ? 32 : __builtin_clz(a.u32);
  // Carry forms follow the recompiler: XER.CA comes from the low 32 bits.
  const uint8_t ca = ctx->xer.ca;
  if constexpr (Op == Alu::kAddc) {
    ctx->xer.ca = a.u32 + b.u32 < a.u32;
    d.u64 = a.u64 + b.u64;
  }
  if constexpr (Op == Alu::kAdde) {
    ctx->xer.ca = (a.u32 + b.u32 < a.u32) | (a.u32 + b.u32 + ca < ca);
    d.u64 = a.u64 + b.u64 + ca;
  }
  if constexpr (Op == Alu::kAddze) {
    const int64_t t = a.s64 + ca;
    ctx->xer.ca = static_cast<uint32_t>(t) < a.u32;
    d.s64 = t;
  }
  if constexpr (Op == Alu::kAddme) {
    ctx->xer.ca = (a.u32 + 0xFFFFFFFFu < a.u32) | (a.u32 + 0xFFFFFFFFu + ca < ca);
    d.u64 = a.u64 + ca + 0xFFFFFFFFFFFFFFFFull;
  }
  if constexpr (Op == Alu::kSubfc) {
    ctx->xer.ca = b.u32 >= a.u32;
    d.u64 = b.u64 - a.u64;
  }
  if constexpr (Op == Alu::kSubfe) {
    ctx->xer.ca = (~a.u32 + b.u32 < ~a.u32) | (~a.u32 + b.u32 + ca < ca);
    d.u64 = ~a.u64 + b.u64 + ca;
  }
  if constexpr (Op == Alu::kSubfze) {
    ctx->xer.ca = ~a.u32 + ca < ~a.u32;
    d.u64 = ~a.u64 + ca;
  }
  if constexpr (Op == Alu::kSubfme) {
    ctx->xer.ca = (~a.u32 + 0xFFFFFFFFu < ~a.u32) | (~a.u32 + 0xFFFFFFFFu + ca < ca);
    d.u64 = ~a.u64 + ca + 0xFFFFFFFFFFFFFFFFull;
  }
  if constexpr (Op == Alu::kMulld)
    d.s64 = static_cast<int64_t>(a.u64 * b.u64);
  if constexpr (Op == Alu::kMulhd)
    d.s64 =
        static_cast<int64_t>((static_cast<__int128>(a.s64) * static_cast<__int128>(b.s64)) >> 64);
  if constexpr (Op == Alu::kMulhdu)
    d.u64 = static_cast<uint64_t>(
        (static_cast<unsigned __int128>(a.u64) * static_cast<unsigned __int128>(b.u64)) >> 64);
  if constexpr (Op == Alu::kDivd)
    d.s64 = (b.s64 && !(a.s64 == INT64_MIN && b.s64 == -1)) ? a.s64 / b.s64 : 0;
  if constexpr (Op == Alu::kDivdu)
    d.u64 = b.u64 ? a.u64 / b.u64 : 0;
  if constexpr (Op == Alu::kNand)
    d.u64 = ~(a.u64 & b.u64);
  if constexpr (Op == Alu::kEqv)
    d.u64 = ~(a.u64 ^ b.u64);
  if constexpr (Op == Alu::kOrc)
    d.u64 = a.u64 | ~b.u64;
  if constexpr (Op == Alu::kSld)
    d.u64 = b.u8 & 0x40 ? 0 : (a.u64 << (b.u8 & 0x7F));
  if constexpr (Op == Alu::kSrd)
    d.u64 = b.u8 & 0x40 ? 0 : (a.u64 >> (b.u8 & 0x7F));
  if constexpr (Op == Alu::kSrad) {
    uint64_t sh = b.u64 & 0x7F;
    if (sh > 0x3F)
      sh = 0x3F;
    ctx->xer.ca = (a.s64 < 0) & (((a.s64 >> sh) << sh) != a.s64);
    if (b.u8 & 0x40)
      ctx->xer.ca = a.s64 < 0;
    d.s64 = a.s64 >> sh;
  }
  if constexpr (Op == Alu::kCntlzd)
    d.u64 = a.u64 == 0 ? 64 : __builtin_clzll(a.u64);
  R(ctx, ip->rd) = d;
  if constexpr (Rc)
    ctx->cr0.Compare<int32_t>(d.s32, 0, ctx->xer);
  VM_NEXT_FWD(d.u64);
}

/** srawi: rb shift. */
template <bool Rc, unsigned W>
VM_HANDLER(Srawi) {
  const PPCRegister a = Gpr<W, kFwRa>(ctx, ip, fwd);
  const uint32_t sh = ip->rb;
  // a.s32 >> 0 is a.s32, and the mask is 0 then, so one form covers both cases.
  ctx->xer.ca = (a.s32 < 0) & ((a.u32 & ip->imm) != 0);
  const uint64_t v = static_cast<uint64_t>(int64_t{a.s32 >> sh});
  R(ctx, ip->rd).u64 = v;
  if constexpr (Rc)
    ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}

/** rlwinm/rlwimi: rb shift, imm low 32 mask bits; Wrap sets the high 32 mask bits too. */
template <bool Insert, bool Wrap, bool Rc, unsigned W>
VM_HANDLER(Rlw) {
  const PPCRegister a = Gpr<W, kFwRa>(ctx, ip, fwd);
  const uint64_t mask = uint64_t{ip->imm} | (Wrap ? 0xFFFFFFFF00000000ull : 0);
  const uint64_t rot = __builtin_rotateleft64(a.u32 | (a.u64 << 32), ip->rb) & mask;
  PPCRegister& d = R(ctx, ip->rd);
  const uint64_t v = Insert ? (rot | (d.u64 & ~mask)) : rot;
  d.u64 = v;
  if constexpr (Rc)
    ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}

/** rldicl (Right: mask from mb) and rldicr (mask to me). rb shift, rc mb or me. */
template <bool Right, bool Rc, unsigned W>
VM_HANDLER(Rld) {
  const uint64_t mask = Right ? (~0ull << (63 - ip->rc)) : (~0ull >> ip->rc);
  const uint64_t v = __builtin_rotateleft64(Gpr<W, kFwRa>(ctx, ip, fwd).u64, ip->rb) & mask;
  R(ctx, ip->rd).u64 = v;
  if constexpr (Rc)
    ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}

/** Mask of bits mb..me in 64 bit numbering, inverted when mb > me, as the recompiler builds it. */
VM_INLINE uint64_t Mask64(uint32_t mb, uint32_t me) {
  mb &= 0x3F;
  me &= 0x3F;
  const uint64_t v = (UINT64_MAX >> mb) ^ (me >= 63 ? 0 : UINT64_MAX >> (me + 1));
  return mb <= me ? v : ~v;
}

/** rlwnm: rd dest, ra source, rb shift slot, imm low 32 mask bits; Wrap sets the high 32 too. */
template <bool Wrap, bool Rc>
VM_HANDLER(Rlwnm) {
  const PPCRegister a = R(ctx, ip->ra);
  const uint64_t mask = uint64_t{ip->imm} | (Wrap ? 0xFFFFFFFF00000000ull : 0);
  PPCRegister& d = R(ctx, ip->rd);
  const uint64_t v = __builtin_rotateleft64(a.u32 | (a.u64 << 32), R(ctx, ip->rb).u8 & 0x1F) & mask;
  d.u64 = v;
  if constexpr (Rc)
    ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}

enum class RldKind { kIc, kImi, kCl, kCr };
/** rldic, rldimi (rb shift) and rldcl, rldcr (rb shift slot): rd dest, ra source, rc mb, imm me. */
template <RldKind K, bool Rc>
VM_HANDLER(RldMask) {
  const uint64_t s = R(ctx, ip->ra).u64;
  PPCRegister& d = R(ctx, ip->rd);
  if constexpr (K == RldKind::kIc)
    d.u64 = __builtin_rotateleft64(s, ip->rb) & Mask64(ip->rc, ip->imm);
  if constexpr (K == RldKind::kImi) {
    const uint64_t mask = Mask64(ip->rc, ip->imm);
    d.u64 = (__builtin_rotateleft64(s, ip->rb) & mask) | (d.u64 & ~mask);
  }
  if constexpr (K == RldKind::kCl)
    d.u64 = __builtin_rotateleft64(s, R(ctx, ip->rb).u8 & 0x3F) & Mask64(ip->rc, 63);
  if constexpr (K == RldKind::kCr)
    d.u64 = __builtin_rotateleft64(s, R(ctx, ip->rb).u8 & 0x3F) & Mask64(0, ip->imm);
  const uint64_t v = d.u64;
  if constexpr (Rc)
    ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}

/** sradi: rd dest, ra source, rb shift. */
template <bool Rc>
VM_HANDLER(Sradi) {
  const PPCRegister a = R(ctx, ip->ra);
  const uint32_t sh = ip->rb;
  PPCRegister& d = R(ctx, ip->rd);
  if (sh) {
    ctx->xer.ca = (a.s64 < 0) & ((a.u64 & ((uint64_t{1} << sh) - 1)) != 0);
    d.s64 = a.s64 >> sh;
  } else {
    ctx->xer.ca = 0;
    d.s64 = a.s64;
  }
  const uint64_t v = d.u64;
  if constexpr (Rc)
    ctx->cr0.Compare<int32_t>(static_cast<int32_t>(v), 0, ctx->xer);
  VM_NEXT_FWD(v);
}

/** subfic: rd, ra, imm. */
VM_HANDLER(Subfic) {
  const PPCRegister a = R(ctx, ip->ra);
  ctx->xer.ca = a.u32 <= ip->imm;
  const uint64_t v = Simm64(ip) - a.u64;
  R(ctx, ip->rd).u64 = v;
  VM_NEXT_FWD(v);
}

/** mfocrf: rd, imm CR field. Other fields read as zero. */
VM_HANDLER(Mfocrf) {
  const PPCCRRegister& f = CR(ctx, ip->imm);
  const unsigned sh = 28 - 4 * ip->imm;
  R(ctx, ip->rd).u64 = static_cast<uint32_t>((f.lt << (sh + 3)) | (f.gt << (sh + 2)) |
                                             (f.eq << (sh + 1)) | (f.so << sh));
  VM_NEXT();
}

template <bool To>
VM_HANDLER(MoveXer) {
  if constexpr (To) {
    const uint64_t v = R(ctx, ip->ra).u64;
    ctx->xer.so = (v & 0x80000000) != 0;
    ctx->xer.ov = (v & 0x40000000) != 0;
    ctx->xer.ca = (v & 0x20000000) != 0;
  } else {
    R(ctx, ip->rd).u64 =
        static_cast<uint32_t>((ctx->xer.so << 31) | (ctx->xer.ov << 30) | (ctx->xer.ca << 29));
  }
  VM_NEXT();
}

/** mftb (Upper false) and mftbu: the 50 MHz guest timebase. */
template <bool Upper>
VM_HANDLER(Mftb) {
  const uint64_t tb = rex::Clock::QueryGuestTickCount();
  R(ctx, ip->rd).u64 = Upper ? tb >> 32 : tb;
  VM_NEXT();
}

VM_HANDLER(Mfmsr) {
  R(ctx, ip->rd).u64 = ctx->msr;
  VM_NEXT();
}

/** mtmsrd: r13 as the source enters the global lock (interrupts off), any other leaves it. */
template <bool FromR13>
VM_HANDLER(Mtmsrd) {
  ctx->msr = (R(ctx, ip->ra).u32 & 0x8002) | (ctx->msr & ~0x8002u);
  if constexpr (FromR13)
    ctx->msr &= ~static_cast<uint32_t>(0x8000);
  VM_NEXT();
}

template <bool Full>
VM_HANDLER(Fence) {
  std::atomic_thread_fence(Full ? std::memory_order_seq_cst : std::memory_order_acq_rel);
  VM_NEXT();
}

struct CmpBits {
  bool lt, gt, eq;
  uint32_t field;
};

/** cmp family. rd CR field, ra slot, rb slot or rb|rc immediate. Writes the field in one store. */
template <typename T, bool Imm, unsigned W>
VM_INLINE CmpBits DoCompare(PPCContext* ctx, const VmInsn* ip, uint64_t fwd) {
  const PPCRegister a = Gpr<W, kFwRa>(ctx, ip, fwd);
  T lhs, rhs;
  if constexpr (std::is_same_v<T, int32_t>)
    lhs = a.s32;
  if constexpr (std::is_same_v<T, uint32_t>)
    lhs = a.u32;
  if constexpr (std::is_same_v<T, int64_t>)
    lhs = a.s64;
  if constexpr (std::is_same_v<T, uint64_t>)
    lhs = a.u64;
  if constexpr (Imm) {
    if constexpr (std::is_signed_v<T>)
      rhs = static_cast<T>(Packed16(ip));
    else
      rhs = static_cast<T>(PackedU16(ip));
  } else {
    const PPCRegister b = Gpr<W, kFwRb>(ctx, ip, fwd);
    if constexpr (std::is_same_v<T, int32_t>)
      rhs = b.s32;
    if constexpr (std::is_same_v<T, uint32_t>)
      rhs = b.u32;
    if constexpr (std::is_same_v<T, int64_t>)
      rhs = b.s64;
    if constexpr (std::is_same_v<T, uint64_t>)
      rhs = b.u64;
  }
  const bool lt = lhs < rhs, gt = lhs > rhs, eq = lhs == rhs;
  // lt, gt, eq, so as four bytes, the PPCCRRegister layout.
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, ip->rd), &field, sizeof(field));
  return {lt, gt, eq, field};
}
static_assert(offsetof(PPCCRRegister, lt) == 0 && offsetof(PPCCRRegister, gt) == 1 &&
              offsetof(PPCCRRegister, eq) == 2 && offsetof(PPCCRRegister, so) == 3);

template <typename T, bool Imm, unsigned W>
VM_HANDLER(Cmp) {
  DoCompare<T, Imm, W>(ctx, ip, fwd);
  VM_NEXT();
}

/** Fused compare and bc on a bit of the same field. imm is the relative target. */
template <typename T, bool Imm, unsigned Bit, bool Sense, unsigned W>
VM_HANDLER(CmpBranch) {
  const CmpBits c = DoCompare<T, Imm, W>(ctx, ip, fwd);
  const bool bit = Bit == 0 ? c.lt : Bit == 1 ? c.gt : c.eq;
  if (bit == Sense) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

enum class CrOp { kAnd, kOr, kXor, kNor, kAndc, kOrc, kEqv, kNand };
/** CR bit ops: rd, ra, rb CR bit numbers. */
template <CrOp Op>
VM_HANDLER(CrLogic) {
  const uint8_t a = CRBit(ctx, ip->ra), b = CRBit(ctx, ip->rb);
  uint8_t r = 0;
  if constexpr (Op == CrOp::kAnd)
    r = a & b;
  if constexpr (Op == CrOp::kOr)
    r = a | b;
  if constexpr (Op == CrOp::kXor)
    r = a ^ b;
  if constexpr (Op == CrOp::kNor)
    r = !(a | b);
  if constexpr (Op == CrOp::kAndc)
    r = a & !b;
  if constexpr (Op == CrOp::kOrc)
    r = a | !b;
  if constexpr (Op == CrOp::kEqv)
    r = !(a ^ b);
  if constexpr (Op == CrOp::kNand)
    r = !(a & b);
  CRBit(ctx, ip->rd) = r;
  VM_NEXT();
}

VM_HANDLER(Mfcr) {
  uint64_t v = 0;
  for (unsigned i = 0; i < 32; ++i)
    v |= CRBit(ctx, i) ? (1u << (31 - i)) : 0;
  R(ctx, ip->rd).u64 = v;
  VM_NEXT();
}

VM_HANDLER(Mtcrf) {
  const uint32_t s = R(ctx, ip->ra).u32;
  for (unsigned field = 0; field < 8; ++field) {
    if (ip->imm & (0x80u >> field)) {
      const unsigned base_bit = 28 - 4 * field;
      for (unsigned b = 0; b < 4; ++b)
        CRBit(ctx, field * 4 + b) = (s & (1u << (base_bit + 3 - b))) != 0;
    }
  }
  VM_NEXT();
}

VM_HANDLER(Mcrf) {
  CR(ctx, ip->rd) = CR(ctx, ip->ra);
  VM_NEXT();
}

enum class Spr { kLr, kCtr };
template <Spr S, bool To, unsigned W>
VM_HANDLER(MoveSpr) {
  uint64_t& spr = S == Spr::kLr ? ctx->lr : ctx->ctr.u64;
  if constexpr (To) {
    spr = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
    VM_NEXT();
  } else {
    const uint64_t v = spr;
    R(ctx, ip->rd).u64 = v;
    VM_NEXT_FWD(v);
  }
}

// ---------------------------------------------------------------------------------------------
// Memory

enum class Ea { kD, kDUpdate, kX, kXUpdate };

template <Ea Mode, bool Ra0, unsigned W>
VM_INLINE uint32_t EffectiveAddress(PPCContext* ctx, const VmInsn* ip, uint64_t fwd) {
  const uint32_t a = Ra0 ? 0u : Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  if constexpr (Mode == Ea::kD || Mode == Ea::kDUpdate)
    return a + ip->imm;
  else
    return a + Gpr<W, kFwRb>(ctx, ip, fwd).u32;
}

/** Integer loads, zero or sign extended. Forwards rd, which the decoder ignores when rd is ra. */
template <typename T, bool Signed, Ea Mode, bool Ra0, unsigned W>
VM_HANDLER(LoadInt) {
  const uint32_t ea = EffectiveAddress<Mode, Ra0, W>(ctx, ip, fwd);
  const T raw = Load<T>(base, ea);
  const uint64_t v = Signed
                         ? static_cast<uint64_t>(int64_t{static_cast<std::make_signed_t<T>>(raw)})
                         : uint64_t{raw};
  R(ctx, ip->rd).u64 = v;
  if constexpr (Mode == Ea::kDUpdate || Mode == Ea::kXUpdate)
    R(ctx, ip->ra).u32 = ea;
  VM_NEXT_FWD(v);
}

template <typename T, Ea Mode, bool Ra0, unsigned W>
VM_HANDLER(StoreInt) {
  const uint32_t ea = EffectiveAddress<Mode, Ra0, W>(ctx, ip, fwd);
  Store<T>(base, ea, static_cast<T>(Gpr<W, kFwRd>(ctx, ip, fwd).u64));
  if constexpr (Mode == Ea::kDUpdate || Mode == Ea::kXUpdate)
    R(ctx, ip->ra).u32 = ea;
  VM_NEXT();
}

/** lfs/lfd/stfs/stfd and their forms. W: GPR address field from fwd; FV: stored FPR from ffwd. */
template <bool Single, bool IsStore, Ea Mode, bool Ra0, unsigned W, bool FV>
VM_HANDLER(FpMem) {
  ctx->fpscr.DisableFlushMode();
  const uint32_t ea = EffectiveAddress<Mode, Ra0, W>(ctx, ip, fwd);
  if constexpr (IsStore) {
    const PPCRegister f = Fpr<FV ? kFwRd : kFwNone, kFwRd>(ctx, ip, ffwd);
    if constexpr (Single)
      Store<uint32_t>(base, ea, std::bit_cast<uint32_t>(static_cast<float>(f.f64)));
    else
      Store<uint64_t>(base, ea, f.u64);
    if constexpr (Mode == Ea::kDUpdate || Mode == Ea::kXUpdate)
      R(ctx, ip->ra).u32 = ea;
    VM_NEXT();
  } else {
    PPCRegister f;
    if constexpr (Single)
      f.f64 = static_cast<double>(std::bit_cast<float>(Load<uint32_t>(base, ea)));
    else
      f.u64 = Load<uint64_t>(base, ea);
    F(ctx, ip->rd) = f;
    if constexpr (Mode == Ea::kDUpdate || Mode == Ea::kXUpdate)
      R(ctx, ip->ra).u32 = ea;
    VM_NEXT_FFWD(f.f64);
  }
}

/** lvx/stvx and their 128 forms. Registers hold the byte reversed vector, as in AOT code. */
/** lvx/stvx body: rd VR, ra and rb GPR slots. I is VmInsn or a VecSlot of a fused pair. */
template <bool IsStore, bool Ra0, typename I>
VM_INLINE void VecMemRun(PPCContext* ctx, uint8_t* base, const I* ip) {
  const uint32_t ea = ((Ra0 ? 0u : R(ctx, ip->ra).u32) + R(ctx, ip->rb).u32) & ~0xFu;
#if defined(__aarch64__)
  uint8_t* v = V(ctx, ip->rd).u8;
  uint8_t* m = Host(base, ea);
  if constexpr (IsStore) {
    const uint8x16_t r = vrev64q_u8(vld1q_u8(v));
    vst1q_u8(m, vextq_u8(r, r, 8));
  } else {
    const uint8x16_t r = vrev64q_u8(vld1q_u8(m));
    vst1q_u8(v, vextq_u8(r, r, 8));
  }
#else
  const auto mask = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(::kVectorMaskL));
  auto* v = reinterpret_cast<simde__m128i*>(V(ctx, ip->rd).u8);
  auto* m = reinterpret_cast<simde__m128i*>(Host(base, ea));
  if constexpr (IsStore)
    simde_mm_store_si128(m, simde_mm_shuffle_epi8(simde_mm_load_si128(v), mask));
  else
    simde_mm_store_si128(v, simde_mm_shuffle_epi8(simde_mm_load_si128(m), mask));
#endif
}

template <bool IsStore, bool Ra0>
VM_HANDLER(VecMem) {
  VecMemRun<IsStore, Ra0>(ctx, base, ip);
  VM_NEXT();
}

/** lhbrx, lwbrx, ldbrx and their stores: X-form, guest memory is read little endian. */
template <typename T, bool IsStore, bool Ra0>
VM_HANDLER(ByteReversed) {
  const uint32_t ea = EffectiveAddress<Ea::kX, Ra0, kFwNone>(ctx, ip, fwd);
  if constexpr (IsStore)
    Store<T>(base, ea, std::byteswap(static_cast<T>(R(ctx, ip->rd).u64)));
  else
    R(ctx, ip->rd).u64 = std::byteswap(Load<T>(base, ea));
  VM_NEXT();
}

/** lwarx, ldarx: keep the raw word as the reservation, as the recompiler does. */
template <typename T, bool Ra0>
VM_HANDLER(LoadReserve) {
  const uint32_t ea = EffectiveAddress<Ea::kX, Ra0, kFwNone>(ctx, ip, fwd);
  T raw;
  std::memcpy(&raw, Host(base, ea), sizeof(T));
  if constexpr (sizeof(T) == 4)
    ctx->reserved.u32 = raw;
  else
    ctx->reserved.u64 = raw;
  R(ctx, ip->rd).u64 = std::byteswap(raw);
  VM_NEXT();
}

/** stwcx., stdcx.: compare and swap against the reservation, cr0.eq on success. */
template <typename T, bool Ra0>
VM_HANDLER(StoreConditional) {
  const uint32_t ea = EffectiveAddress<Ea::kX, Ra0, kFwNone>(ctx, ip, fwd);
  T& expected = sizeof(T) == 4 ? reinterpret_cast<T&>(ctx->reserved.u32)
                               : reinterpret_cast<T&>(ctx->reserved.u64);
  ctx->cr0.lt = 0;
  ctx->cr0.gt = 0;
  ctx->cr0.eq =
      std::atomic_ref<T>(*reinterpret_cast<T*>(Host(base, ea)))
          .compare_exchange_strong(expected, std::byteswap(static_cast<T>(R(ctx, ip->rd).u64)),
                                   std::memory_order_acq_rel, std::memory_order_acquire);
  VM_NEXT();
}

/** dcbz and dcbz128: Xenon zeroes the whole 128 byte line either way. */
template <bool Ra0>
VM_HANDLER(Dcbz) {
  const uint32_t ea = EffectiveAddress<Ea::kX, Ra0, kFwNone>(ctx, ip, fwd) & ~127u;
  std::memset(Host(base, ea), 0, 128);
  VM_NEXT();
}

/** stfiwx: low word of frS. */
template <bool Ra0>
VM_HANDLER(Stfiwx) {
  Store<uint32_t>(base, EffectiveAddress<Ea::kX, Ra0, kFwNone>(ctx, ip, fwd), F(ctx, ip->rd).u32);
  VM_NEXT();
}

/** stmw and lmw: rd first register, ra base slot, imm displacement. */
template <bool IsStore>
VM_HANDLER(Multiple) {
  uint32_t ea = R(ctx, ip->ra).u32 + ip->imm;
  for (uint32_t n = ip->rd; n < 32; ++n, ea += 4) {
    PPCRegister& r = R(ctx, GprSlot(n));
    if constexpr (IsStore)
      Store<uint32_t>(base, ea, r.u32);
    else
      r.u64 = Load<uint32_t>(base, ea);
  }
  VM_NEXT();
}

enum class VecLs {
  kLeft,
  kRight,
  kShiftL,
  kShiftR,
  kStoreLeft,
  kStoreRight,
  kStoreB,
  kStoreH,
  kStoreW
};

/** lvlx, lvrx, lvsl, lvsr and the partial and element stores. rd VR, ra slot, rb slot. */
template <VecLs K, bool Ra0>
VM_HANDLER(VecPartial) {
  const uint32_t ea = EffectiveAddress<Ea::kX, Ra0, kFwNone>(ctx, ip, fwd);
  const unsigned sh = ea & 0xF;
  auto* v = reinterpret_cast<simde__m128i*>(V(ctx, ip->rd).u8);
  auto table = [](const uint8_t* t, unsigned i) {
    return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(t + i * 16));
  };
  auto line = [&] {
    return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(Host(base, ea & ~0xFu)));
  };
  if constexpr (K == VecLs::kLeft)
    simde_mm_store_si128(v, simde_mm_shuffle_epi8(line(), table(::kVectorMaskL, sh)));
  if constexpr (K == VecLs::kRight)
    simde_mm_store_si128(v, sh ? simde_mm_shuffle_epi8(line(), table(::kVectorMaskR, sh))
                               : simde_mm_setzero_si128());
  if constexpr (K == VecLs::kShiftL)
    simde_mm_store_si128(v, table(::kVectorShiftTableL, sh));
  if constexpr (K == VecLs::kShiftR)
    simde_mm_store_si128(v, table(::kVectorShiftTableR, sh));
  if constexpr (K == VecLs::kStoreLeft)
    rex::ppc::simd::StoreVectorLeft(Host(base, ea), ea, simde_mm_load_si128(v));
  if constexpr (K == VecLs::kStoreRight)
    rex::ppc::simd::StoreVectorRight(Host(base, ea & ~0xFu), ea, simde_mm_load_si128(v));
  if constexpr (K == VecLs::kStoreB)
    Store<uint8_t>(base, ea, V(ctx, ip->rd).u8[15 - sh]);
  if constexpr (K == VecLs::kStoreH)
    Store<uint16_t>(base, ea & ~1u, V(ctx, ip->rd).u16[7 - (sh >> 1)]);
  if constexpr (K == VecLs::kStoreW)
    Store<uint32_t>(base, ea & ~3u, V(ctx, ip->rd).u32[3 - (sh >> 2)]);
  VM_NEXT();
}

// ---------------------------------------------------------------------------------------------
// Scalar floating point. rd, ra, rb, rc are FPR numbers: frD, frA, frB, frC.

enum class Fp {
  kAdd,
  kSub,
  kMul,
  kDiv,
  kMadd,
  kMsub,
  kNmadd,
  kNmsub,
  kSel,
  kMr,
  kNeg,
  kAbs,
  kNabs,
  kRsp,
  kCtiwz,
  kCtiw,
  kSqrt,
  kRes,
  kRsqrte,
  kCtid,
  kCtidz,
  kCfid
};

/** Forwards the new frD; W names the FPR field it takes from ffwd. */
template <Fp Op, bool Single, unsigned W>
VM_HANDLER(FpArith) {
  ctx->fpscr.DisableFlushMode();
  PPCRegister& d = F(ctx, ip->rd);
  const PPCRegister fb = Fpr<W, kFwRb>(ctx, ip, ffwd);
  const double a = Fpr<W, kFwRa>(ctx, ip, ffwd).f64, b = fb.f64,
               c = Fpr<W, kFwRc>(ctx, ip, ffwd).f64;
  double r = 0;
  if constexpr (Op == Fp::kAdd)
    r = a + b;
  if constexpr (Op == Fp::kSub)
    r = a - b;
  if constexpr (Op == Fp::kMul)
    r = a * c;
  if constexpr (Op == Fp::kDiv)
    r = a / b;
  if constexpr (Op == Fp::kMadd)
    r = std::fma(a, c, b);
  if constexpr (Op == Fp::kMsub)
    r = std::fma(a, c, -b);
  if constexpr (Op == Fp::kNmadd)
    r = -std::fma(a, c, b);
  if constexpr (Op == Fp::kNmsub)
    r = -std::fma(a, c, -b);
  if constexpr (Op == Fp::kSel)
    r = a >= 0.0 ? c : b;
  if constexpr (Op == Fp::kMr)
    r = b;
  if constexpr (Op == Fp::kRsp)
    r = static_cast<double>(static_cast<float>(b));
  if constexpr (Op == Fp::kSqrt)
    r = std::sqrt(b);
  if constexpr (Op == Fp::kRes || Op == Fp::kRsqrte) {
    d.f64 = Op == Fp::kRes ? rex::ppc::ReciprocalEstimate(b) : rex::ppc::ReciprocalSqrtEstimate(b);
    VM_NEXT_FFWD(d.f64);
  }
  if constexpr (Op == Fp::kCtid || Op == Fp::kCtidz) {
    // Same helpers as recompiled code, so the VM and AOT saturate identically.
    d.s64 = Op == Fp::kCtid ? rex::ppc::FloatToInt64(b) : rex::ppc::FloatToInt64Trunc(b);
    VM_NEXT_FFWD(d.f64);
  }
  if constexpr (Op == Fp::kCfid) {
    d.f64 = static_cast<double>(fb.s64);
    VM_NEXT_FFWD(d.f64);
  }
  if constexpr (Op == Fp::kNeg || Op == Fp::kAbs || Op == Fp::kNabs) {
    const uint64_t bits = fb.u64;
    d.u64 = Op == Fp::kNeg   ? bits ^ 0x8000000000000000ull
            : Op == Fp::kAbs ? bits & ~0x8000000000000000ull
                             : bits | 0x8000000000000000ull;
    VM_NEXT_FFWD(d.f64);
  }
  if constexpr (Op == Fp::kCtiwz || Op == Fp::kCtiw) {
    // SIMDe's cvtsd_si32 returned INT_MIN for 2147483646.5 (rounds to INT_MAX, which fits).
    d.s64 = Op == Fp::kCtiwz ? rex::ppc::FloatToInt32Trunc(b) : rex::ppc::FloatToInt32(b);
    VM_NEXT_FFWD(d.f64);
  }
  const double v = Single ? static_cast<double>(static_cast<float>(r)) : r;
  d.f64 = v;
  VM_NEXT_FFWD(v);
}

VM_HANDLER(Mffs) {
  F(ctx, ip->rd).u64 = ctx->fpscr.LoadFromHost();
  VM_NEXT();
}

/** mtfsf: rb frB, imm mask of the FPSCR bits written. */
VM_HANDLER(Mtfsf) {
  const uint32_t v = F(ctx, ip->rb).u32;
  ctx->fpscr.StoreToHost(
      ip->imm == 0xFFFFFFFFu ? v : (ctx->fpscr.LoadFromHost() & ~ip->imm) | (v & ip->imm));
  VM_NEXT();
}

struct FpCmpBits {
  bool lt, gt, eq, un;
  uint32_t field;
};

/** Single-fcmp floating point compare packing lt, gt, eq, un into one 32-bit CR store. */
VM_INLINE FpCmpBits DoFpCompare(PPCContext* ctx, unsigned crf, double a, double b) {
#if defined(__aarch64__)
  uint32_t lt, gt, eq, un;
  asm("fcmp %d4, %d5\n"
      "cset %w0, mi\n"
      "cset %w1, gt\n"
      "cset %w2, eq\n"
      "cset %w3, vs\n"
      : "=r"(lt), "=r"(gt), "=r"(eq), "=r"(un)
      : "w"(a), "w"(b)
      : "cc");
  const uint32_t field = lt | (gt << 8) | (eq << 16) | (un << 24);
  std::memcpy(&CR(ctx, crf), &field, sizeof(field));
  return {lt != 0, gt != 0, eq != 0, un != 0, field};
#else
  const bool lt = a < b;
  const bool gt = a > b;
  const bool eq = a == b;
  const bool un = !(lt | gt | eq);
  const uint32_t field =
      uint32_t{lt} | (uint32_t{gt} << 8) | (uint32_t{eq} << 16) | (uint32_t{un} << 24);
  std::memcpy(&CR(ctx, crf), &field, sizeof(field));
  return {lt, gt, eq, un, field};
#endif
}

/** fcmpu/fcmpo: rd CR field. */
template <unsigned W>
VM_HANDLER(Fcmp) {
  ctx->fpscr.DisableFlushMode();
  DoFpCompare(ctx, ip->rd, Fpr<W, kFwRa>(ctx, ip, ffwd).f64, Fpr<W, kFwRb>(ctx, ip, ffwd).f64);
  VM_NEXT();
}

// ---------------------------------------------------------------------------------------------
// Vector. rd, ra, rb, rc are VR numbers 0..127.

VM_INLINE simde__m128 Vf(PPCContext* c, unsigned n) {
  return simde_mm_load_ps(V(c, n).f32);
}
VM_INLINE void SetVf(PPCContext* c, unsigned n, simde__m128 v) {
  simde_mm_store_ps(V(c, n).f32, v);
}
VM_INLINE simde__m128i Vi(PPCContext* c, unsigned n) {
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(V(c, n).u8));
}
VM_INLINE void SetVi(PPCContext* c, unsigned n, simde__m128i v) {
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(V(c, n).u8), v);
}

enum class Vec { kAdd, kSub, kMul, kMadd, kNmsub, kDot4, kAnd, kAndc, kOr, kNor, kXor, kPerm };

/** d = op(a, b, c). The madd forms compute a * b + c, the dot form dot(a, b). */
template <Vec Op, typename I>
VM_INLINE void VecArithRun(PPCContext* ctx, const I* ip) {
  const bool nj = ctx->vscr.nj;
  if constexpr (Op <= Vec::kDot4)
    ctx->fpscr.SetFlushMode(nj);
  if constexpr (Op == Vec::kAdd)
    SetVf(ctx, ip->rd, simde_mm_add_ps(Vf(ctx, ip->ra), Vf(ctx, ip->rb)));
  if constexpr (Op == Vec::kSub)
    SetVf(ctx, ip->rd, simde_mm_sub_ps(Vf(ctx, ip->ra), Vf(ctx, ip->rb)));
  if constexpr (Op == Vec::kMul)
    SetVf(ctx, ip->rd, simde_mm_mul_ps(Vf(ctx, ip->ra), Vf(ctx, ip->rb)));
  if constexpr (Op == Vec::kMadd)
    SetVf(ctx, ip->rd,
          rex::ppc::simd::MultiplyAdd(Vf(ctx, ip->ra), Vf(ctx, ip->rb), Vf(ctx, ip->rc), nj));
  if constexpr (Op == Vec::kNmsub)
    SetVf(ctx, ip->rd,
          rex::ppc::simd::NegativeMultiplySubtract(Vf(ctx, ip->ra), Vf(ctx, ip->rb),
                                                   Vf(ctx, ip->rc), nj));
  if constexpr (Op == Vec::kDot4)
    SetVf(ctx, ip->rd, rex::ppc::simd::DotProduct4(Vf(ctx, ip->ra), Vf(ctx, ip->rb), nj));
  if constexpr (Op == Vec::kAnd)
    SetVi(ctx, ip->rd, simde_mm_and_si128(Vi(ctx, ip->ra), Vi(ctx, ip->rb)));
  if constexpr (Op == Vec::kAndc)
    SetVi(ctx, ip->rd, simde_mm_andnot_si128(Vi(ctx, ip->rb), Vi(ctx, ip->ra)));
  if constexpr (Op == Vec::kOr)
    SetVi(ctx, ip->rd, simde_mm_or_si128(Vi(ctx, ip->ra), Vi(ctx, ip->rb)));
  if constexpr (Op == Vec::kNor)
    SetVi(ctx, ip->rd,
          simde_mm_xor_si128(simde_mm_or_si128(Vi(ctx, ip->ra), Vi(ctx, ip->rb)),
                             simde_mm_set1_epi32(-1)));
  if constexpr (Op == Vec::kXor)
    SetVi(ctx, ip->rd, simde_mm_xor_si128(Vi(ctx, ip->ra), Vi(ctx, ip->rb)));
  if constexpr (Op == Vec::kPerm)
    SetVi(ctx, ip->rd,
          rex::ppc::simd::PermuteBytes(Vi(ctx, ip->ra), Vi(ctx, ip->rb), Vi(ctx, ip->rc)));
}

template <Vec Op>
VM_HANDLER(VecArith) {
  VecArithRun<Op>(ctx, ip);
  VM_NEXT();
}

/** Guest element K is lane 3 - K of the byte reversed register. */
template <unsigned K>
VM_INLINE simde__m128i Splat(simde__m128i v) {
  constexpr int kLane = 3 - static_cast<int>(K);
  return simde_mm_shuffle_epi32(v, kLane | kLane << 2 | kLane << 4 | kLane << 6);
}

/** vspltw: rd, rb source. */
template <unsigned K>
VM_HANDLER(Vspltw) {
  SetVi(ctx, ip->rd, Splat<K>(Vi(ctx, ip->rb)));
  VM_NEXT();
}

/** Fused vspltw vT,vB,K with vmulfp128/vmaddfp128 vD,vA,vT: rd vD, ra vA, rb vB, rc vT. */
template <bool Madd, unsigned K>
VM_HANDLER(SplatMul) {
  ctx->fpscr.SetFlushMode(ctx->vscr.nj);
  const simde__m128 splat = simde_mm_castsi128_ps(Splat<K>(Vi(ctx, ip->rb)));
  SetVf(ctx, ip->rc, splat);
  if constexpr (Madd)
    SetVf(ctx, ip->rd,
          rex::ppc::simd::MultiplyAdd(Vf(ctx, ip->ra), splat, Vf(ctx, ip->rd), ctx->vscr.nj));
  else
    SetVf(ctx, ip->rd, simde_mm_mul_ps(Vf(ctx, ip->ra), splat));
  VM_NEXT();
}

// ---------------------------------------------------------------------------------------------
// The remaining VMX and VMX128 ops. Each mirrors its AOT builder in src/codegen/builder/vector.cpp
// so VM and recompiled code agree bit for bit. rd vD, ra vA, rb vB, rc vC, imm the immediate.

enum class VOp : uint8_t {
  kAddUbm,
  kAddUhm,
  kAddUwm,
  kAddSbs,
  kAddShs,
  kAddSws,
  kAddUbs,
  kAddUhs,
  kAddUws,
  kSubUbm,
  kSubUhm,
  kSubUwm,
  kSubSbs,
  kSubShs,
  kSubSws,
  kSubUbs,
  kSubUhs,
  kSubUws,
  kMaxSb,
  kMaxSh,
  kMaxSw,
  kMaxUb,
  kMaxUh,
  kMaxUw,
  kMinSb,
  kMinSh,
  kMinSw,
  kMinUb,
  kMinUh,
  kMinUw,
  kAvgSb,
  kAvgSh,
  kAvgSw,
  kAvgUb,
  kAvgUh,
  kAvgUw,
  kMrghb,
  kMrghh,
  kMrghw,
  kMrglb,
  kMrglh,
  kMrglw,
  kSlb,
  kSlh,
  kSlw,
  kSrb,
  kSrh,
  kSrw,
  kSrab,
  kSrah,
  kSraw,
  kRlh,
  kRlw,
  kSl,
  kSr,
  kSlo,
  kSro,
  kPkuhum,
  kPkuwum,
  kPkuhus,
  kPkuwus,
  kPkshss,
  kPkshus,
  kPkswss,
  kPkswus,
  kPkpx,
  kCmpequb,
  kCmpequh,
  kCmpequw,
  kCmpgtub,
  kCmpgtuh,
  kCmpgtuw,
  kCmpgtsb,
  kCmpgtsh,
  kCmpgtsw,
  // Floating point: these set the host flush mode from VSCR[NJ] first.
  kCmpeqfp,
  kCmpgefp,
  kCmpgtfp,
  kCmpbfp,
  kMaxfp,
  kMinfp,
  kDot3,
  kRefp,
  kRsqrtefp,
  kExptefp,
  kLogefp,
  kRfim,
  kRfin,
  kRfip,
  kRfiz,
  kCfsx,
  kCfux,
  kCtsxs,
  kCtuxs,
  kUpkd3d,
  // Integer again.
  kSel,
  kSldoi,
  kUpkhsb,
  kUpkhsh,
  kUpklsb,
  kUpklsh,
  kSpltb,
  kSplth,
  kSpltw,
  kSplat8,
  kSplat16,
  kSplat32,
  kPermwi,
  kRlimi,
  kMfvscr,
  kMtvscr,
};

constexpr bool IsVecFp(VOp k) {
  return k >= VOp::kCmpeqfp && k <= VOp::kUpkd3d;
}
/** Compares whose CR6 summary reads the byte mask rather than the word mask. */
constexpr bool IsByteMaskCompare(VOp k) {
  return k == VOp::kCmpequb || k == VOp::kCmpequh || k == VOp::kCmpgtub || k == VOp::kCmpgtuh ||
         k == VOp::kCmpgtsb || k == VOp::kCmpgtsh;
}

VM_INLINE simde__m128i Ld(const PPCVRegister& v) {
  return simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(v.u8));
}

/** The vupkd3d128 conversions, numbered as in the AOT builder (format = imm >> 2). */
VM_INLINE void UnpackD3D(PPCVRegister& t, const PPCVRegister& s, uint32_t format) {
  const auto half = [](uint32_t h) {
    uint32_t r = ((h & 0x8000) << 16) | (((h & 0x7C00) + 0x1C000) << 13) | ((h & 0x03FF) << 13);
    return (h & 0x7C00) == 0 ? (h & 0x8000) << 16 : r;
  };
  const auto norm = [](int32_t v, int32_t min) { return v == min ? 0x7FC00000 : v + 0x40400000; };
  switch (format) {
    case 0: {
      constexpr size_t kIndices[] = {3, 0, 1, 2};
      for (size_t i = 0; i < 4; i++)
        t.u32[i] = s.u8[kIndices[i]] | 0x3F800000u;
      break;
    }
    case 1:
      for (size_t i = 0; i < 2; i++)
        t.s32[3 - i] = norm(s.s16[1 - i], -32768);
      t.f32[1] = 0.0f;
      t.f32[0] = 1.0f;
      break;
    case 2: {
      constexpr std::pair<int32_t, size_t> kFields[] = {{22, 3}, {12, 2}, {2, 1}};
      for (const auto& [shift, idx] : kFields)
        t.s32[idx] = norm(static_cast<int32_t>(s.u32[0] << shift) >> 22, -512);
      t.u32[0] = (s.u32[0] >> 30) | 0x3F800000u;
      break;
    }
    case 3:
      for (size_t i = 0; i < 2; i++)
        t.u32[3 - i] = half(s.u16[1 - i]);
      t.f32[1] = 0.0f;
      t.f32[0] = 1.0f;
      break;
    case 4:
      for (size_t i = 0; i < 4; i++)
        t.s32[3 - i] = norm(s.s16[3 - i], -32768);
      break;
    case 5:
      for (size_t i = 0; i < 4; i++)
        t.u32[3 - i] = half(s.u16[3 - i]);
      break;
    default: {  // 6, the decoder rejects 7
      constexpr std::pair<int32_t, size_t> kFields[] = {{44, 3}, {24, 2}, {4, 1}};
      for (const auto& [shift, idx] : kFields)
        t.s32[idx] =
            norm(static_cast<int32_t>(static_cast<int64_t>(s.u64[0] << shift) >> 44), -524288);
      t.u32[0] = static_cast<uint32_t>(s.u64[0] >> 60) | 0x3F800000u;
      break;
    }
  }
}

template <VOp K, bool Rc, typename I>
VM_INLINE void VecOpRun(PPCContext* ctx, const I* ip) {
  namespace simd = rex::ppc::simd;
  if constexpr (IsVecFp(K))
    ctx->fpscr.SetFlushMode(ctx->vscr.nj);
  const bool nj = ctx->vscr.nj;
  const PPCVRegister A = V(ctx, ip->ra), B = V(ctx, ip->rb);
  const simde__m128i a = Ld(A), b = Ld(B);
  const simde__m128 fa = simde_mm_castsi128_ps(a), fb = simde_mm_castsi128_ps(b);
  const uint32_t imm = ip->imm;
  const auto sat = [ctx](bool s) { ctx->vscr.sat |= static_cast<uint8_t>(s); };
  const auto sign = simde_mm_castsi128_ps(simde_mm_set1_epi32(INT32_MIN));
  PPCVRegister t{};
  simde__m128i r = simde_mm_setzero_si128();
  simde__m128 f = simde_mm_setzero_ps();
  constexpr bool kFloatResult =
      K == VOp::kCmpeqfp || K == VOp::kCmpgefp || K == VOp::kCmpgtfp || K == VOp::kMaxfp ||
      K == VOp::kMinfp || K == VOp::kDot3 || K == VOp::kRefp || K == VOp::kRsqrtefp ||
      K == VOp::kExptefp || K == VOp::kLogefp || K == VOp::kRfim || K == VOp::kRfin ||
      K == VOp::kRfip || K == VOp::kRfiz || K == VOp::kCfsx || K == VOp::kCfux;
  constexpr bool kTempResult =
      K == VOp::kSubSws || K == VOp::kSrb || K == VOp::kSrab || K == VOp::kSrw || K == VOp::kSraw ||
      K == VOp::kRlw || K == VOp::kPkuhus || K == VOp::kPkuwus || K == VOp::kPkpx ||
      K == VOp::kPermwi || K == VOp::kRlimi || K == VOp::kUpkd3d || K == VOp::kMfvscr;
  // Modular and saturating add and subtract.
  if constexpr (K == VOp::kAddUbm)
    r = simde_mm_add_epi8(a, b);
  if constexpr (K == VOp::kAddUhm)
    r = simde_mm_add_epi16(a, b);
  if constexpr (K == VOp::kAddUwm)
    r = simde_mm_add_epi32(a, b);
  if constexpr (K == VOp::kAddSbs) {
    sat(simd::IsAddSaturating<8, true>(a, b));
    r = simde_mm_adds_epi8(a, b);
  }
  if constexpr (K == VOp::kAddShs) {
    sat(simd::IsAddSaturating<16, true>(a, b));
    r = simde_mm_adds_epi16(a, b);
  }
  if constexpr (K == VOp::kAddSws) {
    sat(simd::IsAddSaturating<32, true>(a, b));
    const simde__m128i sum = simde_mm_add_epi32(a, b);
    const simde__m128i overflow =
        simde_mm_and_si128(simde_mm_xor_si128(a, sum), simde_mm_xor_si128(b, sum));
    const simde__m128i clamp =
        simde_mm_xor_si128(simde_mm_srai_epi32(a, 31), simde_mm_set1_epi32(0x7FFFFFFF));
    r = simde_mm_castps_si128(simde_mm_blendv_ps(
        simde_mm_castsi128_ps(sum), simde_mm_castsi128_ps(clamp), simde_mm_castsi128_ps(overflow)));
  }
  if constexpr (K == VOp::kAddUbs) {
    sat(simd::IsAddSaturating<8, false>(a, b));
    r = simde_mm_adds_epu8(a, b);
  }
  if constexpr (K == VOp::kAddUhs) {
    sat(simd::IsAddSaturating<16, false>(a, b));
    r = simde_mm_adds_epu16(a, b);
  }
  if constexpr (K == VOp::kAddUws) {
    sat(simd::IsAddSaturating<32, false>(a, b));
    r = simd::AddSaturate<u32>(a, b);
  }
  if constexpr (K == VOp::kSubUbm)
    r = simde_mm_sub_epi8(a, b);
  if constexpr (K == VOp::kSubUhm)
    r = simde_mm_sub_epi16(a, b);
  if constexpr (K == VOp::kSubUwm)
    r = simde_mm_sub_epi32(a, b);
  if constexpr (K == VOp::kSubSbs) {
    sat(simd::IsSubSaturating<8, true>(a, b));
    r = simde_mm_subs_epi8(a, b);
  }
  if constexpr (K == VOp::kSubShs) {
    sat(simd::IsSubSaturating<16, true>(a, b));
    r = simde_mm_subs_epi16(a, b);
  }
  if constexpr (K == VOp::kSubSws) {
    sat(simd::IsSubSaturating<32, true>(a, b));
    for (size_t i = 0; i < 4; i++)
      t.s32[i] = static_cast<int32_t>(
          std::clamp<int64_t>(int64_t(A.s32[i]) - int64_t(B.s32[i]), INT32_MIN, INT32_MAX));
  }
  if constexpr (K == VOp::kSubUbs) {
    sat(simd::IsSubSaturating<8, false>(a, b));
    r = simde_mm_subs_epu8(a, b);
  }
  if constexpr (K == VOp::kSubUhs) {
    sat(simd::IsSubSaturating<16, false>(a, b));
    r = simde_mm_subs_epu16(a, b);
  }
  if constexpr (K == VOp::kSubUws) {
    sat(simd::IsSubSaturating<32, false>(a, b));
    r = simde_mm_sub_epi32(a, simde_mm_min_epu32(a, b));
  }
  // Min, max, average.
  if constexpr (K == VOp::kMaxSb)
    r = simde_mm_max_epi8(a, b);
  if constexpr (K == VOp::kMaxSh)
    r = simde_mm_max_epi16(a, b);
  if constexpr (K == VOp::kMaxSw)
    r = simde_mm_max_epi32(a, b);
  if constexpr (K == VOp::kMaxUb)
    r = simde_mm_max_epu8(a, b);
  if constexpr (K == VOp::kMaxUh)
    r = simde_mm_max_epu16(a, b);
  if constexpr (K == VOp::kMaxUw)
    r = simde_mm_max_epu32(a, b);
  if constexpr (K == VOp::kMinSb)
    r = simde_mm_min_epi8(a, b);
  if constexpr (K == VOp::kMinSh)
    r = simde_mm_min_epi16(a, b);
  if constexpr (K == VOp::kMinSw)
    r = simde_mm_min_epi32(a, b);
  if constexpr (K == VOp::kMinUb)
    r = simde_mm_min_epu8(a, b);
  if constexpr (K == VOp::kMinUh)
    r = simde_mm_min_epu16(a, b);
  if constexpr (K == VOp::kMinUw)
    r = simde_mm_min_epu32(a, b);
  if constexpr (K == VOp::kAvgSb)
    r = simd::Average<i8>(a, b);
  if constexpr (K == VOp::kAvgSh)
    r = simd::Average<i16>(a, b);
  if constexpr (K == VOp::kAvgSw)
    r = simd::Average<i32>(a, b);
  if constexpr (K == VOp::kAvgUb)
    r = simde_mm_avg_epu8(a, b);
  if constexpr (K == VOp::kAvgUh)
    r = simde_mm_avg_epu16(a, b);
  if constexpr (K == VOp::kAvgUw)
    r = simd::Average<u32>(a, b);
  // Merges take vB first: the register is byte reversed.
  if constexpr (K == VOp::kMrghb)
    r = simde_mm_unpackhi_epi8(b, a);
  if constexpr (K == VOp::kMrghh)
    r = simde_mm_unpackhi_epi16(b, a);
  if constexpr (K == VOp::kMrghw)
    r = simde_mm_unpackhi_epi32(b, a);
  if constexpr (K == VOp::kMrglb)
    r = simde_mm_unpacklo_epi8(b, a);
  if constexpr (K == VOp::kMrglh)
    r = simde_mm_unpacklo_epi16(b, a);
  if constexpr (K == VOp::kMrglw)
    r = simde_mm_unpacklo_epi32(b, a);
  // Shifts and rotates.
  if constexpr (K == VOp::kSlb)
    r = simd::ShiftLeftLanes<u8>(a, simde_mm_and_si128(b, simde_mm_set1_epi8(0x7)));
  if constexpr (K == VOp::kSlh)
    r = simd::ShiftLeftLanes<u16>(a, simde_mm_and_si128(b, simde_mm_set1_epi16(0xF)));
  if constexpr (K == VOp::kSrh)
    r = simd::ShiftRightLanes<u16>(a, simde_mm_and_si128(b, simde_mm_set1_epi16(0xF)));
  if constexpr (K == VOp::kSrah)
    r = simd::ShiftRightLanes<i16>(a, simde_mm_and_si128(b, simde_mm_set1_epi16(0xF)));
  if constexpr (K == VOp::kSlw)
    r = simde_mm_sllv_epi32(a, simde_mm_and_si128(b, simde_mm_set1_epi32(0x1F)));
  if constexpr (K == VOp::kSrb)
    for (size_t i = 0; i < 16; i++)
      t.u8[i] = static_cast<uint8_t>(A.u8[i] >> (B.u8[i] & 7));
  if constexpr (K == VOp::kSrab)
    for (size_t i = 0; i < 16; i++)
      t.s8[i] = static_cast<int8_t>(A.s8[i] >> (B.u8[i] & 7));
  if constexpr (K == VOp::kSrw)
    for (size_t i = 0; i < 4; i++)
      t.u32[i] = A.u32[i] >> (B.u32[i] & 0x1F);
  if constexpr (K == VOp::kSraw)
    for (size_t i = 0; i < 4; i++)
      t.s32[i] = A.s32[i] >> (B.u32[i] & 0x1F);
  if constexpr (K == VOp::kRlw)
    for (size_t i = 0; i < 4; i++)
      t.u32[i] = std::rotl(A.u32[i], static_cast<int>(B.u32[i] & 0x1F));
  if constexpr (K == VOp::kRlh) {
    const simde__m128i sh = simde_mm_and_si128(b, simde_mm_set1_epi16(0xF));
    r = simde_mm_or_si128(
        simd::ShiftLeftLanes<u16>(a, sh),
        simd::ShiftRightLanes<u16>(a, simde_mm_sub_epi16(simde_mm_set1_epi16(16), sh)));
  }
  if constexpr (K == VOp::kSl)
    r = simd::ShiftLeftBits(a, b);
  if constexpr (K == VOp::kSr)
    r = simd::ShiftRightBits(a, b);
  if constexpr (K == VOp::kSlo)
    r = simd::ShiftLeftBytes(a, b);
  if constexpr (K == VOp::kSro)
    r = simd::ShiftRightBytes(a, b);
  // Packs take vB as the low half.
  if constexpr (K == VOp::kPkuhum)
    r = simde_mm_packus_epi16(simde_mm_and_si128(b, simde_mm_set1_epi16(0xFF)),
                              simde_mm_and_si128(a, simde_mm_set1_epi16(0xFF)));
  if constexpr (K == VOp::kPkuwum)
    r = simde_mm_packus_epi32(simde_mm_and_si128(b, simde_mm_set1_epi32(0xFFFF)),
                              simde_mm_and_si128(a, simde_mm_set1_epi32(0xFFFF)));
  if constexpr (K == VOp::kPkuhus) {
    sat(simd::IsPackSaturating<16, false>(a, b));
    for (size_t i = 0; i < 8; i++) {
      t.u8[15 - i] = A.u16[7 - i] > 0xFF ? 0xFF : static_cast<uint8_t>(A.u16[7 - i]);
      t.u8[7 - i] = B.u16[7 - i] > 0xFF ? 0xFF : static_cast<uint8_t>(B.u16[7 - i]);
    }
  }
  if constexpr (K == VOp::kPkuwus) {
    sat(simd::IsPackSaturating<32, false>(a, b));
    for (size_t i = 0; i < 4; i++) {
      t.u16[7 - i] = A.u32[3 - i] > 0xFFFF ? 0xFFFF : static_cast<uint16_t>(A.u32[3 - i]);
      t.u16[3 - i] = B.u32[3 - i] > 0xFFFF ? 0xFFFF : static_cast<uint16_t>(B.u32[3 - i]);
    }
  }
  if constexpr (K == VOp::kPkshss) {
    sat(simd::IsPackSaturating<16, true>(a, b));
    r = simde_mm_packs_epi16(b, a);
  }
  if constexpr (K == VOp::kPkshus) {
    sat(simd::IsPackSaturating<16, false>(a, b));
    r = simde_mm_packus_epi16(b, a);
  }
  if constexpr (K == VOp::kPkswss) {
    sat(simd::IsPackSaturating<32, true>(a, b));
    r = simde_mm_packs_epi32(b, a);
  }
  if constexpr (K == VOp::kPkswus) {
    sat(simd::IsPackSaturating<32, false>(a, b));
    r = simde_mm_packus_epi32(b, a);
  }
  if constexpr (K == VOp::kPkpx) {
    const auto px = [](uint32_t x) {
      return static_cast<uint16_t>(((x >> 9) & 0xFC00) | ((x >> 6) & 0x03E0) | ((x >> 3) & 0x001F));
    };
    for (size_t i = 0; i < 4; i++) {
      t.u16[i + 4] = px(A.u32[i]);
      t.u16[i] = px(B.u32[i]);
    }
  }
  // Integer compares.
  if constexpr (K == VOp::kCmpequb)
    r = simde_mm_cmpeq_epi8(a, b);
  if constexpr (K == VOp::kCmpequh)
    r = simde_mm_cmpeq_epi16(a, b);
  if constexpr (K == VOp::kCmpequw)
    r = simde_mm_cmpeq_epi32(a, b);
  if constexpr (K == VOp::kCmpgtub)
    r = simd::CompareGreater<u8>(a, b);
  if constexpr (K == VOp::kCmpgtuh)
    r = simd::CompareGreater<u16>(a, b);
  if constexpr (K == VOp::kCmpgtuw) {
    const simde__m128i bias = simde_mm_set1_epi32(INT32_MIN);
    r = simde_mm_cmpgt_epi32(simde_mm_xor_si128(a, bias), simde_mm_xor_si128(b, bias));
  }
  if constexpr (K == VOp::kCmpgtsb)
    r = simde_mm_cmpgt_epi8(a, b);
  if constexpr (K == VOp::kCmpgtsh)
    r = simde_mm_cmpgt_epi16(a, b);
  if constexpr (K == VOp::kCmpgtsw)
    r = simde_mm_cmpgt_epi32(a, b);
  // Floating point.
  if constexpr (K == VOp::kCmpeqfp)
    f = simde_mm_cmpeq_ps(fa, fb);
  if constexpr (K == VOp::kCmpgefp)
    f = simde_mm_cmpge_ps(fa, fb);
  if constexpr (K == VOp::kCmpgtfp)
    f = simde_mm_cmpgt_ps(fa, fb);
  if constexpr (K == VOp::kCmpbfp) {
    const simde__m128 le = simde_mm_andnot_ps(simde_mm_cmple_ps(fa, fb), sign);
    const simde__m128 ge =
        simde_mm_andnot_ps(simde_mm_cmpge_ps(fa, simde_mm_xor_ps(fb, sign)),
                           simde_mm_castsi128_ps(simde_mm_set1_epi32(0x40000000)));
    r = simde_mm_castps_si128(simde_mm_or_ps(le, ge));
  }
  if constexpr (K == VOp::kMaxfp)
    f = simde_mm_max_ps(fa, fb);
  if constexpr (K == VOp::kMinfp)
    f = simde_mm_min_ps(fa, fb);
  if constexpr (K == VOp::kDot3)
    f = simd::DotProduct3(fa, fb, nj);
  if constexpr (K == VOp::kRefp)
    f = simd::ReciprocalEstimate(fb, nj);
  if constexpr (K == VOp::kRsqrtefp)
    f = simd::ReciprocalSqrtEstimate(fb, nj);
  if constexpr (K == VOp::kExptefp)
    f = simd::Exp2Estimate(fb, nj);
  if constexpr (K == VOp::kLogefp)
    f = simd::Log2Estimate(fb, nj);
  if constexpr (K == VOp::kRfim)
    f = simde_mm_round_ps(fb, SIMDE_MM_FROUND_TO_NEG_INF | SIMDE_MM_FROUND_NO_EXC);
  if constexpr (K == VOp::kRfin)
    f = simde_mm_round_ps(fb, SIMDE_MM_FROUND_TO_NEAREST_INT | SIMDE_MM_FROUND_NO_EXC);
  if constexpr (K == VOp::kRfip)
    f = simde_mm_round_ps(fb, SIMDE_MM_FROUND_TO_POS_INF | SIMDE_MM_FROUND_NO_EXC);
  if constexpr (K == VOp::kRfiz)
    f = simde_mm_round_ps(fb, SIMDE_MM_FROUND_TO_ZERO | SIMDE_MM_FROUND_NO_EXC);
  if constexpr (K == VOp::kCfsx || K == VOp::kCfux) {
    f = K == VOp::kCfsx ? simde_mm_cvtepi32_ps(b) : simd::Convert<f32, u32>(b);
    if (imm)
      f = simde_mm_mul_ps(f, simde_mm_set1_ps(std::ldexp(1.0f, -static_cast<int>(imm))));
  }
  if constexpr (K == VOp::kCtsxs || K == VOp::kCtuxs) {
    const simde__m128 scaled =
        imm ? simde_mm_mul_ps(fb, simde_mm_set1_ps(static_cast<float>(1u << imm))) : fb;
    sat(simd::IsConvertSaturating < K == VOp::kCtsxs > (scaled));
    r = K == VOp::kCtsxs ? simd::ConvertSaturate<i32, f32>(scaled)
                         : simd::ConvertSaturate<u32, f32>(scaled);
  }
  if constexpr (K == VOp::kUpkd3d)
    UnpackD3D(t, B, imm);
  // Select, shifts by immediate, unpacks, splats.
  if constexpr (K == VOp::kSel) {
    const simde__m128i c = Vi(ctx, ip->rc);
    r = simde_mm_or_si128(simde_mm_andnot_si128(c, a), simde_mm_and_si128(c, b));
  }
  if constexpr (K == VOp::kSldoi) {
    // alignr(vA, vB, 16 - sh) with a runtime count: vB is the low half, vA the high half.
    alignas(16) uint8_t pair[32];
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(pair), b);
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(pair + 16), a);
    r = simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(pair + 16 - imm));
  }
  if constexpr (K == VOp::kUpkhsb)
    r = simde_mm_cvtepi8_epi16(simde_mm_unpackhi_epi64(b, b));
  if constexpr (K == VOp::kUpkhsh)
    r = simde_mm_cvtepi16_epi32(simde_mm_unpackhi_epi64(b, b));
  if constexpr (K == VOp::kUpklsb)
    r = simde_mm_cvtepi8_epi16(b);
  if constexpr (K == VOp::kUpklsh)
    r = simde_mm_cvtepi16_epi32(b);
  if constexpr (K == VOp::kSpltb)
    r = simde_mm_set1_epi8(static_cast<int8_t>(B.u8[15 - (imm & 15)]));
  if constexpr (K == VOp::kSplth)
    r = simde_mm_set1_epi16(static_cast<int16_t>(B.u16[7 - (imm & 7)]));
  if constexpr (K == VOp::kSpltw)
    r = simde_mm_set1_epi32(static_cast<int32_t>(B.u32[3 - (imm & 3)]));
  if constexpr (K == VOp::kSplat8)
    r = simde_mm_set1_epi8(static_cast<int8_t>(imm));
  if constexpr (K == VOp::kSplat16)
    r = simde_mm_set1_epi16(static_cast<int16_t>(imm));
  if constexpr (K == VOp::kSplat32)
    r = simde_mm_set1_epi32(static_cast<int32_t>(imm));
  if constexpr (K == VOp::kPermwi)  // imm is the host shuffle: lane j takes lane (imm >> 2j) & 3
    for (size_t j = 0; j < 4; j++)
      t.u32[j] = B.u32[(imm >> (2 * j)) & 3];
  if constexpr (K == VOp::kRlimi) {  // imm low 4 bits the lane mask, bits 4-5 the rotate
    t = V(ctx, ip->rd);
    const uint32_t z = (imm >> 4) & 3;
    for (size_t j = 0; j < 4; j++)
      if (imm & (1u << j))
        t.u32[j] = B.u32[(j - z) & 3];
  }
  if constexpr (K == VOp::kMfvscr) {
    t.u32[0] = ctx->vscr.Read();
  }
  if constexpr (K == VOp::kMtvscr) {
    ctx->vscr.Write(B.u32[0]);
    ctx->fpscr.SetFlushMode(ctx->vscr.nj);
  } else {
    if constexpr (kFloatResult)
      r = simde_mm_castps_si128(f);
    if constexpr (kTempResult)
      r = Ld(t);
    SetVi(ctx, ip->rd, r);
  }
  if constexpr (Rc) {
    PPCCRRegister& cr6 = ctx->cr6;
    if constexpr (K == VOp::kCmpbfp) {
      cr6.SetFromMask(simde_mm_castsi128_ps(simde_mm_or_si128(r, simde_mm_slli_epi32(r, 1))), 0xF);
      cr6.lt = 0;
    } else if constexpr (IsByteMaskCompare(K)) {
      cr6.SetFromMask(r, 0xFFFF);
    } else {
      cr6.SetFromMask(simde_mm_castsi128_ps(r), 0xF);
    }
  }
}

template <VOp K, bool Rc = false>
VM_HANDLER(VecOp) {
  VecOpRun<K, Rc>(ctx, ip);
  VM_NEXT();
}

/**
 * Vector ops a VecPair runs back to back: the hot integer, permute, multiply-add and quadword
 * memory forms of game IDCT, skinning and blend loops.
 */
enum class VK : uint8_t {
  kAddUhm,
  kSubUhm,
  kAddShs,
  kSubShs,
  kSlh,
  kSrah,
  kPkshus,
  kSplat16,
  kMrghh,
  kMrglh,
  kPerm,
  kOr,
  kMadd,
  kLvx,
  kLvx0,  // rA = 0
  kStvx,
  kStvx0,
  kCount
};

/** One op of a VecPair: register fields as in its own record; imm is the c byte sign extended. */
struct VecSlot {
  uint8_t rd, ra, rb, rc;
  uint32_t imm;
};

template <VK K>
VM_INLINE void VecKindRun(PPCContext* ctx, uint8_t* base, uint32_t f) {
  const VecSlot s{static_cast<uint8_t>(f), static_cast<uint8_t>(f >> 8),
                  static_cast<uint8_t>(f >> 16), static_cast<uint8_t>(f >> 24),
                  static_cast<uint32_t>(int32_t{static_cast<int8_t>(f >> 24)})};
  if constexpr (K == VK::kAddUhm)
    VecOpRun<VOp::kAddUhm, false>(ctx, &s);
  if constexpr (K == VK::kSubUhm)
    VecOpRun<VOp::kSubUhm, false>(ctx, &s);
  if constexpr (K == VK::kAddShs)
    VecOpRun<VOp::kAddShs, false>(ctx, &s);
  if constexpr (K == VK::kSubShs)
    VecOpRun<VOp::kSubShs, false>(ctx, &s);
  if constexpr (K == VK::kSlh)
    VecOpRun<VOp::kSlh, false>(ctx, &s);
  if constexpr (K == VK::kSrah)
    VecOpRun<VOp::kSrah, false>(ctx, &s);
  if constexpr (K == VK::kPkshus)
    VecOpRun<VOp::kPkshus, false>(ctx, &s);
  if constexpr (K == VK::kSplat16)
    VecOpRun<VOp::kSplat16, false>(ctx, &s);
  if constexpr (K == VK::kMrghh)
    VecOpRun<VOp::kMrghh, false>(ctx, &s);
  if constexpr (K == VK::kMrglh)
    VecOpRun<VOp::kMrglh, false>(ctx, &s);
  if constexpr (K == VK::kPerm)
    VecArithRun<Vec::kPerm>(ctx, &s);
  if constexpr (K == VK::kOr)
    VecArithRun<Vec::kOr>(ctx, &s);
  if constexpr (K == VK::kMadd)
    VecArithRun<Vec::kMadd>(ctx, &s);
  if constexpr (K == VK::kLvx || K == VK::kLvx0 || K == VK::kStvx || K == VK::kStvx0)
    VecMemRun<K == VK::kStvx || K == VK::kStvx0, K == VK::kLvx0 || K == VK::kStvx0>(ctx, base, &s);
}

/** Two adjacent vector ops in one record: rd..rc hold the first's fields, imm the second's. */
template <VK K0, VK K1>
VM_HANDLER(VecPair) {
  uint64_t p;
  std::memcpy(&p, &ip->rd, sizeof(p));
  VecKindRun<K0>(ctx, base, static_cast<uint32_t>(p));
  VecKindRun<K1>(ctx, base, static_cast<uint32_t>(p >> 32));
  VM_NEXT();
}

/** vpkd3d128: Type, Mask and Shift are the instruction's three immediates. */
template <uint32_t Type, uint32_t Mask, uint32_t Shift>
VM_HANDLER(VecPackD3D) {
  ctx->fpscr.SetFlushMode(ctx->vscr.nj);
  ctx->vscr.sat |= rex::ppc::simd::PackD3D<Type, Mask, Shift>(V(ctx, ip->rd), V(ctx, ip->rb));
  VM_NEXT();
}

template <uint32_t... I>
constexpr std::array<HandlerFn, sizeof...(I)> PackD3DTable(std::integer_sequence<uint32_t, I...>) {
  return {&VecPackD3D<I / 16, (I / 4) % 4, I % 4>...};
}
constexpr auto kPackD3D = PackD3DTable(std::make_integer_sequence<uint32_t, 7 * 16>{});

// ---------------------------------------------------------------------------------------------
// Other superinstructions

/** lis rA,hi followed by addi/ori rD,rA,lo. ra rA, rd rD, rb|rc hi, imm rD's final value. */
VM_HANDLER(LisPair) {
  R(ctx, ip->ra).s64 = static_cast<int32_t>(static_cast<uint32_t>(Packed16(ip)) << 16);
  const uint64_t v = Simm64(ip);
  R(ctx, ip->rd).u64 = v;
  VM_NEXT_FWD(v);
}

/** addi rD,rA,simm then bdnz. rb|rc simm, imm relative target. */
template <unsigned W>
VM_HANDLER(AddiBdnz) {
  const uint64_t v = Gpr<W, kFwRa>(ctx, ip, fwd).u64 + static_cast<uint64_t>(int64_t{Packed16(ip)});
  R(ctx, ip->rd).u64 = v;
  fwd = v;
  --ctx->ctr.u64;
  if (ctx->ctr.u32 != 0) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

/** rlwinm rT,rS (no wrap) as fused pairs pack it: ra rT, rb rS, imm sh | mb << 8 | me << 16. */
template <unsigned W>
VM_INLINE uint64_t FusedRotate(PPCContext* ctx, const VmInsn* ip, uint64_t fwd) {
  const uint32_t sh = ip->imm & 31, mb = (ip->imm >> 8) & 31, me = (ip->imm >> 16) & 31;
  const uint64_t mask = (0xFFFFFFFFu >> mb) & (0xFFFFFFFFu << (31 - me));
  const PPCRegister s = Gpr<W, kFwRb>(ctx, ip, fwd);
  const uint64_t t = __builtin_rotateleft64(s.u32 | (s.u64 << 32), sh) & mask;
  R(ctx, ip->ra).u64 = t;
  return t;
}

/** rlwinm rT,... then add/or/xor/and rD,rX,rT: rd rD, rc rX. rT stays in a host register. */
template <Alu Op, unsigned W>
VM_HANDLER(RotateAlu) {
  const uint64_t t = FusedRotate<W>(ctx, ip, fwd);
  const uint64_t x = ip->rc == ip->ra ? t : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  uint64_t r = 0;
  if constexpr (Op == Alu::kAdd)
    r = x + t;
  if constexpr (Op == Alu::kOr)
    r = x | t;
  if constexpr (Op == Alu::kXor)
    r = x ^ t;
  if constexpr (Op == Alu::kAnd)
    r = x & t;
  R(ctx, ip->rd).u64 = r;
  VM_NEXT_FWD(r);
}

/** rlwinm rT,... then lwzx rD,rX,rT (scaled index gather): rd rD, rc rX. */
template <unsigned W>
VM_HANDLER(RotateLwzx) {
  const uint64_t t = FusedRotate<W>(ctx, ip, fwd);
  const uint32_t x = ip->rc == ip->ra ? static_cast<uint32_t>(t) : Gpr<W, kFwRc>(ctx, ip, fwd).u32;
  const uint64_t v = Load<uint32_t>(base, x + static_cast<uint32_t>(t));
  R(ctx, ip->rd).u64 = v;
  VM_NEXT_FWD(v);
}

/** The ALU ops AluPair fuses: add, mullw, and, or, xor (all commutative). */
constexpr Alu kPairOps[] = {Alu::kAdd, Alu::kMullw, Alu::kAnd, Alu::kOr, Alu::kXor};

template <Alu Op>
uint64_t PairOp(uint64_t a, uint64_t b) {
  if constexpr (Op == Alu::kAdd)
    return a + b;
  if constexpr (Op == Alu::kMullw)
    return static_cast<uint64_t>(int64_t{static_cast<int32_t>(a)} * static_cast<int32_t>(b));
  if constexpr (Op == Alu::kAnd)
    return a & b;
  if constexpr (Op == Alu::kOr)
    return a | b;
  if constexpr (Op == Alu::kXor)
    return a ^ b;
}

/** Two ALU ops into one register, rD = op2(op1(rA, rB), rC). The middle value never reaches ctx. */
template <Alu Op1, Alu Op2, unsigned W>
VM_HANDLER(AluPair) {
  const uint64_t t = PairOp<Op1>(Gpr<W, kFwRa>(ctx, ip, fwd).u64, Gpr<W, kFwRb>(ctx, ip, fwd).u64);
  const uint64_t r = PairOp<Op2>(t, Gpr<W, kFwRc>(ctx, ip, fwd).u64);
  R(ctx, ip->rd).u64 = r;
  VM_NEXT_FWD(r);
}

/**
 * lwz/stw rD,d(rA) then addi rA,rA,step. imm low half d, high half step. Forwards the load's rD,
 * or rA after a store (rD for a load whose rD is rA, which then holds the stepped value).
 */
template <bool IsStore, unsigned W>
VM_HANDLER(WordStep) {
  const int32_t d = static_cast<int16_t>(ip->imm & 0xFFFF);
  const uint64_t step = static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm >> 16)});
  const uint64_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  const uint32_t ea = static_cast<uint32_t>(a) + static_cast<uint32_t>(d);
  if constexpr (IsStore) {
    Store<uint32_t>(base, ea, Gpr<W, kFwRd>(ctx, ip, fwd).u32);
    const uint64_t na = a + step;
    R(ctx, ip->ra).u64 = na;
    VM_NEXT_FWD(na);
  } else {
    const uint64_t v = Load<uint32_t>(base, ea);
    R(ctx, ip->rd).u64 = v;
    const uint64_t na = (ip->rd == ip->ra ? v : a) + step;
    R(ctx, ip->ra).u64 = na;
    VM_NEXT_FWD(ip->rd == ip->ra ? na : v);
  }
}

/**
 * Two lwz or two stw off one base: rd and rc the registers, ra the base, imm the displacements
 * (low half first). The decoder never pairs a load whose first rD is the base.
 */
template <bool IsStore, unsigned W, bool Plain = true>
VM_HANDLER(WordPair) {
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  if constexpr (Plain) {
    // The MMIO path needs a stack frame; a separate handler keeps it off this one.
    if (!IsNoMmio(ea0) || !IsNoMmio(ea1)) [[unlikely]]
      [[clang::musttail]] return WordPair<IsStore, W, false>(ctx, base, ip, fwd, th, ffwd);
  }
  if constexpr (IsStore) {
    if constexpr (Plain) {
      const uint32_t v0 = std::byteswap(R(ctx, ip->rd).u32);
      const uint32_t v1 = std::byteswap(R(ctx, ip->rc).u32);
      std::memcpy(Host(base, ea0), &v0, 4);
      std::memcpy(Host(base, ea1), &v1, 4);
    } else {
      Store<uint32_t>(base, ea0, R(ctx, ip->rd).u32);
      Store<uint32_t>(base, ea1, R(ctx, ip->rc).u32);
    }
    VM_NEXT();
  } else {
    uint32_t v0, v1;
    if constexpr (Plain) {
      std::memcpy(&v0, Host(base, ea0), 4);
      std::memcpy(&v1, Host(base, ea1), 4);
      v0 = std::byteswap(v0);
      v1 = std::byteswap(v1);
    } else {
      v0 = Load<uint32_t>(base, ea0);
      v1 = Load<uint32_t>(base, ea1);
    }
    R(ctx, ip->rd).u64 = v0;
    R(ctx, ip->rc).u64 = v1;
    VM_NEXT_FWD(v1);
  }
}

/** Mixed-width 2-load off one base: rd, rc dests, ra base, imm d0|(d1<<16). */
template <typename T0, typename T1, unsigned W, bool Plain = true>
VM_HANDLER(MixedLoadPair) {
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea0) || !IsNoMmio(ea1)) [[unlikely]]
      [[clang::musttail]] return MixedLoadPair<T0, T1, W, false>(ctx, base, ip, fwd, th, ffwd);
    T0 raw0;
    T1 raw1;
    std::memcpy(&raw0, Host(base, ea0), sizeof(T0));
    std::memcpy(&raw1, Host(base, ea1), sizeof(T1));
    if constexpr (sizeof(T0) > 1)
      raw0 = std::byteswap(raw0);
    if constexpr (sizeof(T1) > 1)
      raw1 = std::byteswap(raw1);
    R(ctx, ip->rd).u64 = raw0;
    const uint64_t v1 = raw1;
    R(ctx, ip->rc).u64 = v1;
    VM_NEXT_FWD(v1);
  } else {
    R(ctx, ip->rd).u64 = Load<T0>(base, ea0);
    const uint64_t v1 = Load<T1>(base, ea1);
    R(ctx, ip->rc).u64 = v1;
    VM_NEXT_FWD(v1);
  }
}

/**
 * 4-load struct read off one base (wide record):
 * ip:   rd=d0, ra=base, rb=d1, rc=d2, imm=disp0|(disp1<<16)
 * ip+1: rd=d3, ra=widths (2 bits each: 0=u8, 1=u16, 2=u32), imm=disp2|(disp3<<16)
 */
[[gnu::noinline]] VM_HANDLER(StructLoad4Slow) {
  const uint32_t a = R(ctx, ip->ra).u32;
  const uint32_t eas[4] = {
      a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)}),
      a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)}),
      a + static_cast<uint32_t>(int32_t{static_cast<int16_t>((ip + 1)->imm)}),
      a + static_cast<uint32_t>(int32_t{static_cast<int16_t>((ip + 1)->imm >> 16)}),
  };
  const uint8_t dsts[4] = {ip->rd, ip->rb, ip->rc, (ip + 1)->rd};
  const uint8_t widths = (ip + 1)->ra;
  uint64_t last = 0;
  for (unsigned idx = 0; idx < 4; ++idx) {
    const unsigned w = (widths >> (2 * idx)) & 3u;
    last = w == 0 ? Load<uint8_t>(base, eas[idx])
           : w == 1 ? Load<uint16_t>(base, eas[idx])
                    : Load<uint32_t>(base, eas[idx]);
    R(ctx, dsts[idx]).u64 = last;
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, last, th, ffwd);
}

template <typename T0, typename T1, typename T2, typename T3, unsigned W>
VM_HANDLER(StructLoad4) {
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  const uint32_t ea2 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>((ip + 1)->imm)});
  const uint32_t ea3 =
      a + static_cast<uint32_t>(int32_t{static_cast<int16_t>((ip + 1)->imm >> 16)});
  if (!IsNoMmio(ea0) || !IsNoMmio(ea1) || !IsNoMmio(ea2) || !IsNoMmio(ea3)) [[unlikely]]
    [[clang::musttail]] return StructLoad4Slow(ctx, base, ip, fwd, th, ffwd);
  auto rd_plain = [&](auto tag, uint32_t ea) -> uint64_t {
    using T = decltype(tag);
    T v;
    std::memcpy(&v, Host(base, ea), sizeof(T));
    if constexpr (sizeof(T) > 1)
      v = std::byteswap(v);
    return v;
  };
  R(ctx, ip->rd).u64 = rd_plain(T0{}, ea0);
  R(ctx, ip->rb).u64 = rd_plain(T1{}, ea1);
  R(ctx, ip->rc).u64 = rd_plain(T2{}, ea2);
  const uint64_t v3 = rd_plain(T3{}, ea3);
  R(ctx, (ip + 1)->rd).u64 = v3;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, v3, th, ffwd);
}

/**
 * 4-load struct read off one base fused with in-place op1 ; rlwinm ; op2 (wide 2-record):
 *   load0 d0,off0(rP) ; load1 d1,off1(rP) ; load2 d2,off2(rP) ; load3 d3,off3(rP) ;
 *   op1 d0, d0, d1 ; rlwinm d0, d0, sh, mask ; op2 d0, d0, d2
 * ip:   rd=d0, ra=rP, rb=d1, rc=d2, imm=mask32
 * ip+1: 16 bytes = { d3, sh, max_end, widths, off0, off1, off2, off3, ... }
 */
template <Alu Op1, Alu Op2>
[[gnu::noinline]] VM_HANDLER(StructLoad4MixSlow) {
  const uint32_t a = R(ctx, ip->ra).u32;
  uint8_t meta[8];
  std::memcpy(meta, ip + 1, sizeof(meta));
  const uint8_t widths = meta[3];
  uint64_t vals[4];
  for (unsigned idx = 0; idx < 4; ++idx) {
    const uint32_t ea = a + meta[4 + idx];
    const unsigned w = (widths >> (2 * idx)) & 3u;
    vals[idx] = w == 0 ? Load<uint8_t>(base, ea)
                : w == 1 ? Load<uint16_t>(base, ea)
                         : Load<uint32_t>(base, ea);
  }
  R(ctx, ip->rb).u64 = vals[1];
  R(ctx, ip->rc).u64 = vals[2];
  R(ctx, meta[0]).u64 = vals[3];
  const uint64_t x = PairOp<Op1>(vals[0], vals[1]);
  const uint64_t t =
      __builtin_rotateleft64(static_cast<uint32_t>(x) | (x << 32), meta[1]) & ip->imm;
  const uint64_t r = PairOp<Op2>(vals[2], t);
  R(ctx, ip->rd).u64 = r;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, r, th, ffwd);
}

template <typename T0, typename T1, typename T2, typename T3, Alu Op1, Alu Op2, unsigned W>
VM_HANDLER(StructLoad4Mix) {
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  uint8_t meta[8];
  std::memcpy(meta, ip + 1, sizeof(meta));
  if (!IsContiguousRam(a, meta[2])) [[unlikely]]
    [[clang::musttail]] return StructLoad4MixSlow<Op1, Op2>(ctx, base, ip, fwd, th, ffwd);
  const uint8_t* p = Host(base, a);
  auto rd_plain = [&](auto tag, uint32_t off) -> uint64_t {
    using T = decltype(tag);
    T v;
    std::memcpy(&v, p + off, sizeof(T));
    if constexpr (sizeof(T) > 1)
      v = std::byteswap(v);
    return v;
  };
  const uint64_t v0 = rd_plain(T0{}, meta[4]);
  const uint64_t v1 = rd_plain(T1{}, meta[5]);
  const uint64_t v2 = rd_plain(T2{}, meta[6]);
  const uint64_t v3 = rd_plain(T3{}, meta[7]);
  R(ctx, ip->rb).u64 = v1;
  R(ctx, ip->rc).u64 = v2;
  R(ctx, meta[0]).u64 = v3;
  const uint64_t x = PairOp<Op1>(v0, v1);
  const uint64_t t =
      __builtin_rotateleft64(static_cast<uint32_t>(x) | (x << 32), meta[1]) & ip->imm;
  const uint64_t r = PairOp<Op2>(v2, t);
  R(ctx, ip->rd).u64 = r;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, r, th, ffwd);
}

/**
 * Scaled table gather + 2 ALU ops + store/store-update (wide 2-record):
 *   rlwinm rT, rD, sh, mask ; lwzx rG, rTbl, rT ; op1 rD, rD, rG ; op2 rD, rD, rC ;
 *   stw/stwu rD, disp16(rOut)
 * ip:   rd=rD, ra=rTbl, rb=rC, rc=rOut, imm=mask32
 * ip+1: 16 bytes = { rG, rT, sh, 0, disp16_lo, disp16_hi, ... }
 */
template <Alu Op1, Alu Op2, bool Update>
[[gnu::noinline]] VM_HANDLER(GatherAluStoreSlow) {
  const uint64_t s = R(ctx, ip->rd).u64;
  uint8_t meta[8];
  std::memcpy(meta, ip + 1, sizeof(meta));
  int16_t disp16;
  std::memcpy(&disp16, meta + 4, 2);
  const uint64_t t =
      __builtin_rotateleft64(static_cast<uint32_t>(s) | (s << 32), meta[2]) & ip->imm;
  const uint32_t ea_tbl = R(ctx, ip->ra).u32 + static_cast<uint32_t>(t);
  const uint32_t ea_out = R(ctx, ip->rc).u32 + static_cast<uint32_t>(int32_t{disp16});
  R(ctx, meta[1]).u64 = t;
  const uint64_t g = Load<uint32_t>(base, ea_tbl);
  R(ctx, meta[0]).u64 = g;
  const uint64_t v = PairOp<Op2>(PairOp<Op1>(s, g), R(ctx, ip->rb).u64);
  R(ctx, ip->rd).u64 = v;
  Store<uint32_t>(base, ea_out, static_cast<uint32_t>(v));
  if constexpr (Update)
    R(ctx, ip->rc).u32 = ea_out;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, v, th, ffwd);
}

template <Alu Op1, Alu Op2, bool Update, unsigned W>
VM_HANDLER(GatherAluStore) {
  const uint64_t s = Gpr<W, kFwRd>(ctx, ip, fwd).u64;
  uint8_t meta[8];
  std::memcpy(meta, ip + 1, sizeof(meta));
  int16_t disp16;
  std::memcpy(&disp16, meta + 4, 2);
  const uint64_t t =
      __builtin_rotateleft64(static_cast<uint32_t>(s) | (s << 32), meta[2]) & ip->imm;
  const uint32_t ea_tbl =
      static_cast<uint32_t>(R(ctx, ip->ra).u64) + static_cast<uint32_t>(t);
  const uint32_t ea_out =
      static_cast<uint32_t>(R(ctx, ip->rc).u64) + static_cast<uint32_t>(int32_t{disp16});
  if (!IsNoMmio(ea_tbl) || !IsNoMmio(ea_out)) [[unlikely]]
    [[clang::musttail]] return GatherAluStoreSlow<Op1, Op2, Update>(ctx, base, ip, fwd, th, ffwd);
  if (meta[1] != meta[0])
    R(ctx, meta[1]).u64 = t;
  uint32_t raw;
  std::memcpy(&raw, Host(base, ea_tbl), 4);
  const uint64_t g = std::byteswap(raw);
  R(ctx, meta[0]).u64 = g;
  const uint64_t v = PairOp<Op2>(PairOp<Op1>(s, g), R(ctx, ip->rb).u64);
  R(ctx, ip->rd).u64 = v;
  const uint32_t be = std::byteswap(static_cast<uint32_t>(v));
  std::memcpy(Host(base, ea_out), &be, 4);
  if constexpr (Update)
    R(ctx, ip->rc).u32 = ea_out;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, v, th, ffwd);
}

/**
 * Counted bdnz struct-walk + table-gather + stream-store + writeback loop (wide 3-record):
 *   load0..3 d0..d3, off0..3(rP) ; op1 d0,d0,d1 ; rlwinm d0,d0,sh1,mask1 ; op2 d0,d0,d2 ;
 *   rlwinm rT,d0,sh2,mask2 ; lwzx rG,rTbl,rT ; op3 d0,d0,rG ; op4 d0,d0,d3 ;
 *   stw/stwu d0,disp_out(rOut) ; op5 rAcc,rAcc,d0 ; stw rAcc,disp_wb(rP) ;
 *   addi rP,rP,stride ; bdnz loop
 * ip:   rd=d0, ra=rP, rb=d1, rc=d2, imm=mask1
 * ip+1: 16B = { d3, rTbl, rOut, rAcc, rG, rT, sh1, sh2, mask2(4B), off0..3(4B) }
 * ip+2: 16B = { max_end, widths, disp_wb, 0, disp_out(2B), stride(2B), ops(4B), 0(4B) }
 */
[[gnu::noinline]] VM_HANDLER(CountedStructLoopSlow) {
  uint8_t m1[16], m2[16];
  std::memcpy(m1, ip + 1, 16);
  std::memcpy(m2, ip + 2, 16);
  uint32_t mask2, ops;
  int16_t disp_out, stride;
  std::memcpy(&mask2, m1 + 8, 4);
  std::memcpy(&disp_out, m2 + 4, 2);
  std::memcpy(&stride, m2 + 6, 2);
  std::memcpy(&ops, m2 + 8, 4);
  const uint32_t mask1 = ip->imm;
  const uint8_t d0 = ip->rd, rP = ip->ra, d1 = ip->rb, d2 = ip->rc;
  const uint8_t d3 = m1[0], rTbl = m1[1], rOut = m1[2], rAcc = m1[3], rG = m1[4], rT = m1[5];
  const uint8_t sh1 = m1[6], sh2 = m1[7], widths = m2[1], disp_wb = m2[2];
  const bool upd = ((ops >> 20) & 1u) != 0;
  auto apply = [](unsigned k, uint64_t a, uint64_t b) -> uint64_t {
    switch (k) {
      case 0:
        return a + b;
      case 1:
        return static_cast<uint64_t>(int64_t{static_cast<int32_t>(a)} * static_cast<int32_t>(b));
      case 2:
        return a & b;
      case 3:
        return a | b;
      default:
        return a ^ b;
    }
  };
  uint64_t p64 = R(ctx, rP).u64;
  uint32_t out32 = R(ctx, rOut).u32;
  const uint32_t tbl32 = R(ctx, rTbl).u32;
  uint64_t acc = R(ctx, rAcc).u64;
  uint64_t ctr = ctx->ctr.u64;
  uint64_t v1 = 0, v2 = 0, v3 = 0, t2 = 0, g = 0, v = 0;
  uint32_t iters = 0;
  for (;;) {
    const uint32_t p32 = static_cast<uint32_t>(p64);
    uint64_t vals[4];
    for (unsigned idx = 0; idx < 4; ++idx) {
      const uint32_t ea = p32 + m1[12 + idx];
      const unsigned w = (widths >> (2 * idx)) & 3u;
      vals[idx] = w == 0 ? Load<uint8_t>(base, ea)
                  : w == 1 ? Load<uint16_t>(base, ea)
                           : Load<uint32_t>(base, ea);
    }
    v1 = vals[1];
    v2 = vals[2];
    v3 = vals[3];
    const uint64_t x = apply(ops & 0xFu, vals[0], v1);
    const uint64_t t1 = __builtin_rotateleft64(static_cast<uint32_t>(x) | (x << 32), sh1) & mask1;
    const uint64_t m = apply((ops >> 4) & 0xFu, v2, t1);
    t2 = __builtin_rotateleft64(static_cast<uint32_t>(m) | (m << 32), sh2) & mask2;
    g = Load<uint32_t>(base, tbl32 + static_cast<uint32_t>(t2));
    v = apply((ops >> 12) & 0xFu, apply((ops >> 8) & 0xFu, m, g), v3);
    const uint32_t ea_out = out32 + static_cast<uint32_t>(int32_t{disp_out});
    Store<uint32_t>(base, ea_out, static_cast<uint32_t>(v));
    if (upd)
      out32 = ea_out;
    acc = apply((ops >> 16) & 0xFu, acc, v);
    Store<uint32_t>(base, p32 + disp_wb, static_cast<uint32_t>(acc));
    p64 += static_cast<uint64_t>(int64_t{stride});
    --ctr;
    if (static_cast<uint32_t>(ctr) == 0)
      break;
    if ((++iters & 1023u) == 0 && StopRequested(th)) [[unlikely]] {
      R(ctx, rP).u64 = p64;
      if (upd)
        R(ctx, rOut).u32 = out32;
      R(ctx, rAcc).u64 = acc;
      ctx->ctr.u64 = ctr;
      return;
    }
  }
  R(ctx, d0).u64 = v;
  R(ctx, d1).u64 = v1;
  R(ctx, d2).u64 = v2;
  R(ctx, d3).u64 = v3;
  if (rT != rG)
    R(ctx, rT).u64 = t2;
  R(ctx, rG).u64 = g;
  if (upd)
    R(ctx, rOut).u32 = out32;
  R(ctx, rAcc).u64 = acc;
  R(ctx, rP).u64 = p64;
  ctx->ctr.u64 = ctr;
  [[clang::musttail]] return (ip + 3)->fn(ctx, base, ip + 3, p64, th, ffwd);
}

template <typename T2, typename T3, Alu Op1, Alu Op2, Alu Op3, Alu Op4, Alu Op5, bool StreamUpd>
VM_HANDLER(CountedStructLoop) {
  const uint8_t* m1 = reinterpret_cast<const uint8_t*>(ip + 1);
  const uint8_t* m2 = reinterpret_cast<const uint8_t*>(ip + 2);
  uint32_t mask2;
  int16_t disp_out, stride;
  std::memcpy(&mask2, m1 + 8, 4);
  std::memcpy(&disp_out, m2 + 4, 2);
  std::memcpy(&stride, m2 + 6, 2);
  const uint64_t ctr = ctx->ctr.u64;
  const uint32_t low = static_cast<uint32_t>(ctr);
  // Leave the very last iteration (low == 1) to CountedStructLoopSlow so dead loop-internal temps
  // (v1, v2, v3, t2, g, v) never need to stay live across iterations, keeping this handler frameless.
  if (low == 1u) [[unlikely]] {
    [[clang::musttail]] return CountedStructLoopSlow(ctx, base, ip, fwd, th, ffwd);
  }
  const uint32_t chunk = (low == 0 || low > 1025u) ? 1024u : (low - 1u);
  const uint64_t p64 = R(ctx, ip->ra).u64;
  const uint32_t p32 = static_cast<uint32_t>(p64);
  const uint32_t out32 = static_cast<uint32_t>(R(ctx, m1[2]).u64);
  const uint32_t tbl32 = static_cast<uint32_t>(R(ctx, m1[1]).u64);
  const uint64_t p_span = uint64_t{chunk - 1} * static_cast<uint64_t>(stride) + m2[0];
  const uint64_t tbl_span = uint64_t{mask2} + 4u;
  const uint64_t out_span =
      (StreamUpd ? uint64_t{chunk} : 1ull) * static_cast<uint64_t>(disp_out) + 4u;
  if (stride < 0 || disp_out < 0 || !IsContiguousRam(p32, p_span) ||
      !IsContiguousRam(tbl32, tbl_span) || !IsContiguousRam(out32, out_span)) [[unlikely]] {
    [[clang::musttail]] return CountedStructLoopSlow(ctx, base, ip, fwd, th, ffwd);
  }
  const uint64_t new_p64 =
      p64 + static_cast<uint64_t>(int64_t{stride} * static_cast<int64_t>(chunk));
  R(ctx, ip->ra).u64 = new_p64;
  if constexpr (StreamUpd)
    R(ctx, m1[2]).u32 = out32 + static_cast<uint32_t>(disp_out) * chunk;
  ctx->ctr.u64 = ctr - chunk;

  uint8_t* pp = Host(base, p32);
  const uint8_t* tbl_ptr = Host(base, tbl32);
  uint8_t* out_ptr = Host(base, out32);
  uint64_t acc = R(ctx, m1[3]).u64;
  uint32_t rem = chunk;
  do {
    uint32_t r0, r1;
    T2 r2;
    T3 r3;
    std::memcpy(&r0, pp + m1[12], 4);
    std::memcpy(&r1, pp + m1[13], 4);
    std::memcpy(&r2, pp + m1[14], sizeof(T2));
    std::memcpy(&r3, pp + m1[15], sizeof(T3));
    const uint64_t v0 = std::byteswap(r0);
    const uint64_t v1 = std::byteswap(r1);
    const uint64_t v2 = sizeof(T2) > 1 ? std::byteswap(r2) : r2;
    const uint64_t v3 = sizeof(T3) > 1 ? std::byteswap(r3) : r3;
    const uint64_t x = PairOp<Op1>(v0, v1);
    const uint64_t t1 =
        __builtin_rotateleft64(static_cast<uint32_t>(x) | (x << 32), m1[6]) & ip->imm;
    const uint64_t m = PairOp<Op2>(v2, t1);
    uint32_t mk2;
    std::memcpy(&mk2, m1 + 8, 4);
    const uint64_t t2 = __builtin_rotateleft64(static_cast<uint32_t>(m) | (m << 32), m1[7]) & mk2;
    uint32_t rg;
    std::memcpy(&rg, tbl_ptr + t2, 4);
    const uint64_t g = std::byteswap(rg);
    const uint64_t v = PairOp<Op4>(PairOp<Op3>(m, g), v3);
    const uint32_t be_v = std::byteswap(static_cast<uint32_t>(v));
    int16_t dout, st;
    std::memcpy(&dout, m2 + 4, 2);
    std::memcpy(&st, m2 + 6, 2);
    if constexpr (StreamUpd) {
      out_ptr += dout;
      std::memcpy(out_ptr, &be_v, 4);
    } else {
      std::memcpy(out_ptr + dout, &be_v, 4);
    }
    acc = PairOp<Op5>(acc, v);
    const uint32_t be_acc = std::byteswap(static_cast<uint32_t>(acc));
    std::memcpy(pp + m2[2], &be_acc, 4);
    pp += st;
  } while (--rem);
  R(ctx, m1[3]).u64 = acc;
  if (StopRequested(th)) [[unlikely]]
    return;
  VM_GOTO(ip);
}

/** 3 or 4 consecutive stw off one base (wide record): ip rd=s0,ra=base,rb=s1,rc=s2, ip+1 rd=s3. */
template <bool Quad, bool Plain = true>
VM_HANDLER(WordStoreMulti) {
  const uint32_t a = R(ctx, ip->ra).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  const uint32_t ea2 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>((ip + 1)->imm)});
  uint32_t ea3 = 0;
  if constexpr (Quad)
    ea3 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>((ip + 1)->imm >> 16)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea0) || !IsNoMmio(ea1) || !IsNoMmio(ea2) || (Quad && !IsNoMmio(ea3))) [[unlikely]]
      [[clang::musttail]] return WordStoreMulti<Quad, false>(ctx, base, ip, fwd, th, ffwd);
    const uint32_t v0 = std::byteswap(R(ctx, ip->rd).u32);
    const uint32_t v1 = std::byteswap(R(ctx, ip->rb).u32);
    const uint32_t v2 = std::byteswap(R(ctx, ip->rc).u32);
    std::memcpy(Host(base, ea0), &v0, 4);
    std::memcpy(Host(base, ea1), &v1, 4);
    std::memcpy(Host(base, ea2), &v2, 4);
    if constexpr (Quad) {
      const uint32_t v3 = std::byteswap(R(ctx, (ip + 1)->rd).u32);
      std::memcpy(Host(base, ea3), &v3, 4);
    }
  } else {
    Store<uint32_t>(base, ea0, R(ctx, ip->rd).u32);
    Store<uint32_t>(base, ea1, R(ctx, ip->rb).u32);
    Store<uint32_t>(base, ea2, R(ctx, ip->rc).u32);
    if constexpr (Quad)
      Store<uint32_t>(base, ea3, R(ctx, (ip + 1)->rd).u32);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/** 3 consecutive lwz off one base (wide record): ip rd=d0,ra=base,rb=d1,rc=d2, ip+1 imm=disp2. */
template <unsigned W, bool Plain = true>
VM_HANDLER(WordLoadTriple) {
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  const uint32_t ea2 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>((ip + 1)->imm)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea0) || !IsNoMmio(ea1) || !IsNoMmio(ea2)) [[unlikely]]
      [[clang::musttail]] return WordLoadTriple<W, false>(ctx, base, ip, fwd, th, ffwd);
    uint32_t v0, v1, v2;
    std::memcpy(&v0, Host(base, ea0), 4);
    std::memcpy(&v1, Host(base, ea1), 4);
    std::memcpy(&v2, Host(base, ea2), 4);
    R(ctx, ip->rd).u64 = std::byteswap(v0);
    R(ctx, ip->rb).u64 = std::byteswap(v1);
    const uint64_t r2 = std::byteswap(v2);
    R(ctx, ip->rc).u64 = r2;
    [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, r2, th, ffwd);
  } else {
    R(ctx, ip->rd).u64 = Load<uint32_t>(base, ea0);
    R(ctx, ip->rb).u64 = Load<uint32_t>(base, ea1);
    const uint64_t r2 = Load<uint32_t>(base, ea2);
    R(ctx, ip->rc).u64 = r2;
    [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, r2, th, ffwd);
  }
}

/**
 * op1 rX, rA, rB ; rlwinm rT, rX, sh, mb, me (no wrap) ; op2 rD, rY, rT (wide record):
 * ip:   rd=rD, ra=rA, rb=rB, rc=rY, imm=precomputed 32-bit mask
 * ip+1: rd=rX, ra=rT, rb=sh
 */
template <Alu Op1, Alu Op2, bool InPlace, unsigned W>
VM_HANDLER(AluRotateAlu) {
  const uint64_t x = PairOp<Op1>(Gpr<W, kFwRa>(ctx, ip, fwd).u64, Gpr<W, kFwRb>(ctx, ip, fwd).u64);
  const uint64_t t =
      __builtin_rotateleft64(static_cast<uint32_t>(x) | (x << 32), (ip + 1)->rb) & ip->imm;
  uint64_t y;
  if constexpr (InPlace) {
    y = Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  } else {
    const uint8_t rx = (ip + 1)->rd, rt = (ip + 1)->ra;
    R(ctx, rx).u64 = x;
    R(ctx, rt).u64 = t;
    y = ip->rc == rt ? t : ip->rc == rx ? x : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  }
  const uint64_t r = PairOp<Op2>(y, t);
  R(ctx, ip->rd).u64 = r;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, r, th, ffwd);
}

/**
 * Two consecutive rlwinm + xor/add/or/and into one register (wide record, e.g. xorshift/mix):
 *   rlwinm rT, rD, sh0, mb0, me0 ; op rD, rD, rT ; rlwinm rT, rD, sh1, mb1, me1 ; op rD, rD, rT
 * ip:   rd=rD, ra=rT, rb=sh0, rc=sh1, imm=mask0
 * ip+1: imm=mask1
 */
template <Alu Op, unsigned W>
VM_HANDLER(RotateAlu2) {
  const uint64_t d0 = Gpr<W, kFwRd>(ctx, ip, fwd).u64;
  const uint64_t t0 =
      __builtin_rotateleft64(static_cast<uint32_t>(d0) | (d0 << 32), ip->rb) & ip->imm;
  const uint64_t d1 = PairOp<Op>(d0, t0);
  const uint64_t t1 =
      __builtin_rotateleft64(static_cast<uint32_t>(d1) | (d1 << 32), ip->rc) & (ip + 1)->imm;
  R(ctx, ip->ra).u64 = t1;
  const uint64_t d2 = PairOp<Op>(d1, t1);
  R(ctx, ip->rd).u64 = d2;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, d2, th, ffwd);
}

/**
 * Two ALU ops where op2 reads op1's result into a different register (e.g. mullw rT; add rD,rD,rT):
 * rd=rD, ra=rA, rb=rB, rc=rT. Writes both rT and rD.
 */
template <Alu Op1, Alu Op2, unsigned W>
VM_HANDLER(AluPairDiff) {
  const uint64_t t = PairOp<Op1>(Gpr<W, kFwRa>(ctx, ip, fwd).u64, Gpr<W, kFwRb>(ctx, ip, fwd).u64);
  R(ctx, ip->rc).u64 = t;
  const uint64_t r = PairOp<Op2>(Gpr<W, kFwRd>(ctx, ip, fwd).u64, t);
  R(ctx, ip->rd).u64 = r;
  VM_NEXT_FWD(r);
}

/**
 * Single ALU op followed by stw/stwu of its result: rd=rD, ra=rA, rb=rB, rc=rP, imm=disp.
 * Decoder guarantees rP != rD (and rP != 0).
 */
template <Alu Op, bool Update, unsigned W, bool Plain = true>
VM_HANDLER(AluStore) {
  const uint32_t ea = R(ctx, ip->rc).u32 + ip->imm;
  if constexpr (Plain) {
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return AluStore<Op, Update, W, false>(ctx, base, ip, fwd, th, ffwd);
  }
  const uint64_t v = PairOp<Op>(Gpr<W, kFwRa>(ctx, ip, fwd).u64, Gpr<W, kFwRb>(ctx, ip, fwd).u64);
  R(ctx, ip->rd).u64 = v;
  if constexpr (Plain) {
    const uint32_t be = std::byteswap(static_cast<uint32_t>(v));
    std::memcpy(Host(base, ea), &be, 4);
  } else {
    Store<uint32_t>(base, ea, static_cast<uint32_t>(v));
  }
  if constexpr (Update)
    R(ctx, ip->rc).u32 = ea;
  VM_NEXT_FWD(v);
}

/**
 * Two ALU ops into rD followed by stw/stwu rD, disp(rP) (wide record):
 * ip:   rd=rD, ra=rA, rb=rB, rc=rC, imm=disp
 * ip+1: rd=rP (decoder guarantees rP != rD and rP != 0).
 */
template <Alu Op1, Alu Op2, bool Update, unsigned W, bool Plain = true>
VM_HANDLER(AluPairStore) {
  const uint8_t rp = (ip + 1)->rd;
  const uint32_t ea = R(ctx, rp).u32 + ip->imm;
  if constexpr (Plain) {
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return AluPairStore<Op1, Op2, Update, W, false>(ctx, base, ip, fwd, th,
                                                                          ffwd);
  }
  const uint64_t t = PairOp<Op1>(Gpr<W, kFwRa>(ctx, ip, fwd).u64, Gpr<W, kFwRb>(ctx, ip, fwd).u64);
  const uint64_t v = PairOp<Op2>(t, Gpr<W, kFwRc>(ctx, ip, fwd).u64);
  R(ctx, ip->rd).u64 = v;
  if constexpr (Plain) {
    const uint32_t be = std::byteswap(static_cast<uint32_t>(v));
    std::memcpy(Host(base, ea), &be, 4);
  } else {
    Store<uint32_t>(base, ea, static_cast<uint32_t>(v));
  }
  if constexpr (Update)
    R(ctx, rp).u32 = ea;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, v, th, ffwd);
}

/** stwu rS, disp(rA) then bdnz target: rd=rS, ra=rA, rb|rc=disp16, imm=rel_target. */
template <unsigned W, bool Plain = true>
VM_HANDLER(StwuBdnz) {
  const uint32_t ea =
      Gpr<W, kFwRa>(ctx, ip, fwd).u32 + static_cast<uint32_t>(int32_t{Packed16(ip)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return StwuBdnz<W, false>(ctx, base, ip, fwd, th, ffwd);
    const uint32_t be = std::byteswap(Gpr<W, kFwRd>(ctx, ip, fwd).u32);
    std::memcpy(Host(base, ea), &be, 4);
  } else {
    Store<uint32_t>(base, ea, Gpr<W, kFwRd>(ctx, ip, fwd).u32);
  }
  R(ctx, ip->ra).u32 = ea;
  --ctx->ctr.u64;
  if (ctx->ctr.u32 != 0) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

/** Precomputed-mask RotateLwzx (wide record): ip rd=rD,ra=rT,rb=rS,rc=rX,imm=mask; ip+1 rb=sh. */
template <unsigned W, bool Plain = true>
VM_HANDLER(RotateLwzxFast) {
  const PPCRegister s = Gpr<W, kFwRb>(ctx, ip, fwd);
  const uint64_t t = __builtin_rotateleft64(s.u32 | (s.u64 << 32), (ip + 1)->rb) & ip->imm;
  const uint32_t x = ip->rc == ip->ra ? static_cast<uint32_t>(t) : Gpr<W, kFwRc>(ctx, ip, fwd).u32;
  const uint32_t ea = x + static_cast<uint32_t>(t);
  if constexpr (Plain) {
    // Check IsNoMmio before writing rT so the slow path sees the unmutated source if rT == rS.
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return RotateLwzxFast<W, false>(ctx, base, ip, fwd, th, ffwd);
    R(ctx, ip->ra).u64 = t;
    uint32_t raw;
    std::memcpy(&raw, Host(base, ea), 4);
    const uint64_t v = std::byteswap(raw);
    R(ctx, ip->rd).u64 = v;
    [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, v, th, ffwd);
  } else {
    R(ctx, ip->ra).u64 = t;
    const uint64_t v = Load<uint32_t>(base, ea);
    R(ctx, ip->rd).u64 = v;
    [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, v, th, ffwd);
  }
}

/**
 * Contiguous block of N lfs/stfs/lfd/stfd off one base, consecutive FPRs fD..fD+N-1 at offsets
 * d, d+stride, ..., d+(N-1)*stride. rd=first_fpr, ra=base_slot, rb=N, imm=base_disp.
 */
template <bool Single, bool IsStore>
[[gnu::noinline]] VM_HANDLER(FpBlockSlow) {
  ctx->fpscr.DisableFlushMode();
  const uint32_t a = R(ctx, ip->ra).u32;
  const uint32_t base_ea = a + ip->imm;
  const uint32_t n = ip->rb;
  constexpr uint32_t kStride = Single ? 4u : 8u;
  double last = ffwd;
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t ea = base_ea + k * kStride;
    if constexpr (IsStore) {
      if constexpr (Single)
        Store<uint32_t>(base, ea,
                        std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rd + k).f64)));
      else
        Store<uint64_t>(base, ea, F(ctx, ip->rd + k).u64);
    } else {
      PPCRegister f;
      if constexpr (Single)
        f.f64 = static_cast<double>(std::bit_cast<float>(Load<uint32_t>(base, ea)));
      else
        f.u64 = Load<uint64_t>(base, ea);
      F(ctx, ip->rd + k) = f;
      last = f.f64;
    }
  }
  if constexpr (IsStore) {
    VM_NEXT();
  } else {
    VM_NEXT_FFWD(last);
  }
}

template <bool Single, bool IsStore, unsigned N, unsigned W>
VM_HANDLER(FpBlock) {
  ctx->fpscr.DisableFlushMode();
  const uint32_t ea = Gpr<W, kFwRa>(ctx, ip, fwd).u32 + ip->imm;
  constexpr uint32_t kStride = Single ? 4u : 8u;
  if (!IsContiguousRam(ea, N * kStride)) [[unlikely]]
    [[clang::musttail]] return FpBlockSlow<Single, IsStore>(ctx, base, ip, fwd, th, ffwd);
  uint8_t* mem = Host(base, ea);
  PPCRegister* fbase = &F(ctx, ip->rd);
  if constexpr (IsStore) {
#if defined(__aarch64__)
    if constexpr (Single && (N == 4 || N == 6)) {
      const float64x2_t d01 = vld1q_f64(&fbase[0].f64);
      const float64x2_t d23 = vld1q_f64(&fbase[2].f64);
      const float32x4_t f03 = vcvt_high_f32_f64(vcvt_f32_f64(d01), d23);
      vst1q_u8(mem, vrev32q_u8(vreinterpretq_u8_f32(f03)));
      if constexpr (N == 6) {
        const float64x2_t d45 = vld1q_f64(&fbase[4].f64);
        const float32x2_t f45 = vcvt_f32_f64(d45);
        vst1_u8(mem + 16, vrev32_u8(vreinterpret_u8_f32(f45)));
      }
      VM_NEXT();
    }
#endif
    for (unsigned k = 0; k < N; ++k) {
      if constexpr (Single) {
        const uint32_t be =
            std::byteswap(std::bit_cast<uint32_t>(static_cast<float>(fbase[k].f64)));
        std::memcpy(mem + k * 4, &be, 4);
      } else {
        const uint64_t be = std::byteswap(fbase[k].u64);
        std::memcpy(mem + k * 8, &be, 8);
      }
    }
    VM_NEXT();
  } else {
#if defined(__aarch64__)
    if constexpr (Single && (N == 4 || N == 6)) {
      const float32x4_t f03 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(mem)));
      const float64x2_t d01 = vcvt_f64_f32(vget_low_f32(f03));
      const float64x2_t d23 = vcvt_high_f64_f32(f03);
      vst1q_f64(&fbase[0].f64, d01);
      vst1q_f64(&fbase[2].f64, d23);
      if constexpr (N == 6) {
        const float32x2_t f45 = vreinterpret_f32_u8(vrev32_u8(vld1_u8(mem + 16)));
        const float64x2_t d45 = vcvt_f64_f32(f45);
        vst1q_f64(&fbase[4].f64, d45);
        VM_NEXT_FFWD(vgetq_lane_f64(d45, 1));
      } else {
        VM_NEXT_FFWD(vgetq_lane_f64(d23, 1));
      }
    }
#endif
    double last = 0.0;
    for (unsigned k = 0; k < N; ++k) {
      if constexpr (Single) {
        uint32_t raw;
        std::memcpy(&raw, mem + k * 4, 4);
        last = static_cast<double>(std::bit_cast<float>(std::byteswap(raw)));
        fbase[k].f64 = last;
      } else {
        uint64_t raw;
        std::memcpy(&raw, mem + k * 8, 8);
        fbase[k].u64 = std::byteswap(raw);
        last = fbase[k].f64;
      }
    }
    VM_NEXT_FFWD(last);
  }
}

/**
 * Contiguous N single-precision stfs off rA followed by addi rA,rA,step ; bdnz target (wide):
 * ip:   rd=first_fpr, ra=base_slot, rb=N, imm=base_disp (low 16) | step (high 16)
 * ip+1: imm=relative target
 */
[[gnu::noinline]] VM_HANDLER(FpBlockStoreBdnzSlow) {
  ctx->fpscr.DisableFlushMode();
  const uint64_t a = R(ctx, ip->ra).u64;
  const uint32_t base_ea =
      static_cast<uint32_t>(a) + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint64_t step = static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm >> 16)});
  const uint32_t n = ip->rb;
  for (uint32_t k = 0; k < n; ++k) {
    Store<uint32_t>(base, base_ea + k * 4,
                    std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rd + k).f64)));
  }
  const uint64_t na = a + step;
  R(ctx, ip->ra).u64 = na;
  fwd = na;
  --ctx->ctr.u64;
  if (ctx->ctr.u32 != 0) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

template <unsigned N>
VM_HANDLER(FpBlockStoreBdnz) {
  ctx->fpscr.DisableFlushMode();
  const uint64_t a = R(ctx, ip->ra).u64;
  const uint32_t ea =
      static_cast<uint32_t>(a) + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  if (!IsContiguousRam(ea, N * 4u)) [[unlikely]]
    [[clang::musttail]] return FpBlockStoreBdnzSlow(ctx, base, ip, fwd, th, ffwd);
  uint8_t* mem = Host(base, ea);
  const PPCRegister* fbase = &F(ctx, ip->rd);
#if defined(__aarch64__)
  if constexpr (N == 4 || N == 6) {
    const float64x2_t d01 = vld1q_f64(&fbase[0].f64);
    const float64x2_t d23 = vld1q_f64(&fbase[2].f64);
    const float32x4_t f03 = vcvt_high_f32_f64(vcvt_f32_f64(d01), d23);
    vst1q_u8(mem, vrev32q_u8(vreinterpretq_u8_f32(f03)));
    if constexpr (N == 6) {
      const float64x2_t d45 = vld1q_f64(&fbase[4].f64);
      const float32x2_t f45 = vcvt_f32_f64(d45);
      vst1_u8(mem + 16, vrev32_u8(vreinterpret_u8_f32(f45)));
    }
  } else
#endif
  {
    for (unsigned k = 0; k < N; ++k) {
      const uint32_t be = std::byteswap(std::bit_cast<uint32_t>(static_cast<float>(fbase[k].f64)));
      std::memcpy(mem + k * 4, &be, 4);
    }
  }
  const uint64_t step = static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm >> 16)});
  const uint64_t na = a + step;
  R(ctx, ip->ra).u64 = na;
  fwd = na;
  --ctx->ctr.u64;
  if (ctx->ctr.u32 != 0) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/** Evaluates one single-precision FP op (or fneg) from packed register numbers. */
template <Fp Op>
VM_INLINE double EvalFpS(PPCContext* ctx, uint8_t rd, uint8_t ra, uint8_t rb, uint8_t rc) {
  PPCRegister& d = F(ctx, rd);
  if constexpr (Op == Fp::kNeg) {
    d.u64 = F(ctx, rb).u64 ^ 0x8000000000000000ull;
    return d.f64;
  } else {
    double r = 0.0;
    if constexpr (Op == Fp::kAdd)
      r = F(ctx, ra).f64 + F(ctx, rb).f64;
    if constexpr (Op == Fp::kSub)
      r = F(ctx, ra).f64 - F(ctx, rb).f64;
    if constexpr (Op == Fp::kMul)
      r = F(ctx, ra).f64 * F(ctx, rc).f64;
    if constexpr (Op == Fp::kMadd)
      r = std::fma(F(ctx, ra).f64, F(ctx, rc).f64, F(ctx, rb).f64);
    const double s = static_cast<double>(static_cast<float>(r));
    d.f64 = s;
    return s;
  }
}

/** Two consecutive single-precision FP ops in one 16-byte record: op0 in rd..rc, op1 in imm. */
template <Fp Op0, Fp Op1>
VM_HANDLER(FpPairArith) {
  ctx->fpscr.DisableFlushMode();
  EvalFpS<Op0>(ctx, ip->rd, ip->ra, ip->rb, ip->rc);
  const uint32_t m = ip->imm;
  const double last = EvalFpS<Op1>(ctx, m & 0xFF, (m >> 8) & 0xFF, (m >> 16) & 0xFF, m >> 24);
  VM_NEXT_FFWD(last);
}

/** Three consecutive single-precision FP ops in a 2-record wide op: op0 ip, op1 ip->imm, op2 ip+1. */
template <Fp Op0, Fp Op1, Fp Op2>
VM_HANDLER(FpTripleArith) {
  ctx->fpscr.DisableFlushMode();
  EvalFpS<Op0>(ctx, ip->rd, ip->ra, ip->rb, ip->rc);
  const uint32_t m = ip->imm;
  EvalFpS<Op1>(ctx, m & 0xFF, (m >> 8) & 0xFF, (m >> 16) & 0xFF, m >> 24);
  const VmInsn* n = ip + 1;
  const double last = EvalFpS<Op2>(ctx, n->rd, n->ra, n->rb, n->rc);
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, last);
}

/**
 * Six consecutive single-precision FP ops in one 2-record wide op (e.g. 2x 3D vector updates):
 * ip: rd..rc = op0, imm = op1; ip+1 (16 bytes): four packed uint32_t words for op2..op5.
 */
template <Fp Op0, Fp Op1, Fp Op2, Fp Op3, Fp Op4, Fp Op5>
VM_HANDLER(FpArith6) {
  ctx->fpscr.DisableFlushMode();
  auto run_packed = [&](auto tag_op, uint32_t m) -> double {
    return EvalFpS<tag_op.value>(ctx, m & 0xFF, (m >> 8) & 0xFF, (m >> 16) & 0xFF, m >> 24);
  };
  EvalFpS<Op0>(ctx, ip->rd, ip->ra, ip->rb, ip->rc);
  run_packed(std::integral_constant<Fp, Op1>{}, ip->imm);
  uint32_t p[4];
  std::memcpy(p, ip + 1, sizeof(p));
  run_packed(std::integral_constant<Fp, Op2>{}, p[0]);
  run_packed(std::integral_constant<Fp, Op3>{}, p[1]);
  run_packed(std::integral_constant<Fp, Op4>{}, p[2]);
  const double last = run_packed(std::integral_constant<Fp, Op5>{}, p[3]);
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, last);
}

/**
 * Fused FP compare-and-skip block (wide 2-record op):
 *   fcmpu/fcmpo crF, fA, fB ; bc crF, +(16 or 20) ; fp0 ; fp1 ; fp2 ; [addi/li rD, rS, simm]
 * On the common skip path (taken), jumps straight to ip+2 with zero extra FP work; on the body
 * path, executes fp0..fp2 + optional addi inline without extra dispatches or int->FP stalls.
 */
template <Fp Op0, Fp Op1, Fp Op2>
VM_HANDLER(FcmpSkipFp3Addi) {
  ctx->fpscr.DisableFlushMode();
  const uint8_t meta = ip->rd;
  const FpCmpBits c = DoFpCompare(ctx, meta & 7u, F(ctx, ip->ra).f64, F(ctx, ip->rb).f64);
  const unsigned shift = ((meta >> 3) & 3u) * 8u;
  const bool taken = (((c.field >> shift) & 1u) != 0) == (((meta >> 5) & 1u) != 0);
  if (taken) [[likely]]
    [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
  auto run_fp = [&](auto tag_op, uint32_t m) {
    constexpr Fp Op = tag_op.value;
    PPCRegister& d = F(ctx, m & 0xFF);
    if constexpr (Op == Fp::kNeg) {
      d.f64 = -F(ctx, (m >> 16) & 0xFF).f64;
    } else {
      double r = 0.0;
      if constexpr (Op == Fp::kAdd)
        r = F(ctx, (m >> 8) & 0xFF).f64 + F(ctx, (m >> 16) & 0xFF).f64;
      if constexpr (Op == Fp::kSub)
        r = F(ctx, (m >> 8) & 0xFF).f64 - F(ctx, (m >> 16) & 0xFF).f64;
      if constexpr (Op == Fp::kMul)
        r = F(ctx, (m >> 8) & 0xFF).f64 * F(ctx, m >> 24).f64;
      if constexpr (Op == Fp::kMadd)
        r = std::fma(F(ctx, (m >> 8) & 0xFF).f64, F(ctx, m >> 24).f64, F(ctx, (m >> 16) & 0xFF).f64);
      d.f64 = static_cast<double>(static_cast<float>(r));
    }
  };
  uint32_t p[3];
  std::memcpy(p, ip + 1, sizeof(p));
  run_fp(std::integral_constant<Fp, Op0>{}, ip->imm);
  run_fp(std::integral_constant<Fp, Op1>{}, p[0]);
  run_fp(std::integral_constant<Fp, Op2>{}, p[1]);
  if (meta & 0x40u) {
    const uint64_t src = (meta & 0x80u) ? 0 : R(ctx, (p[2] >> 16) & 0xFF).u64;
    R(ctx, ip->rc).u64 = src + static_cast<uint64_t>(int64_t{static_cast<int16_t>(p[2])});
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/**
 * Counted bdnz scalar-FP 6-element array update loop (wide 4-record):
 *   lfs f0..f0+5, d_ld..d_ld+20(rP) ; fp0..fp5 ;
 *   fcmpu/fcmpo crF, fA, fB ; bc crF, +(16 or 20) ; cfp0..cfp2 ; [addi/li rD, rS, simm] ;
 *   stfs f0..f0+5, d_st..d_st+20(rP) ; addi rP, rP, stride ; bdnz loop
 * ip:   rd=f0, ra=rP, rb=cmp_fa, rc=cmp_fb, imm=d_ld(u16)|(d_st<<16)
 * ip+1: 16B = { fp0, fp1, fp2, fp3 }
 * ip+2: 16B = { fp4, fp5, cfp0, cfp1 }
 * ip+3: 16B = { cfp2(4B), addi_word(4B), meta(1B) | op_kinds(21b)<<8, stride(i16), max_end(u16) }
 */
[[gnu::noinline]] VM_HANDLER(CountedFpArrayLoopSlow) {
  ctx->fpscr.DisableFlushMode();
  uint32_t w1[4], w2[4], w3[4];
  std::memcpy(w1, ip + 1, 16);
  std::memcpy(w2, ip + 2, 16);
  std::memcpy(w3, ip + 3, 16);
  const int32_t d_ld = static_cast<int16_t>(ip->imm & 0xFFFF);
  const int32_t d_st = static_cast<int16_t>(ip->imm >> 16);
  const uint8_t meta = static_cast<uint8_t>(w3[2] & 0xFF);
  const uint32_t op_kinds = w3[2] >> 8;
  const int16_t stride = static_cast<int16_t>(w3[3] & 0xFFFF);
  const uint32_t addi_word = w3[1];
  const uint8_t addi_rd = static_cast<uint8_t>(addi_word >> 24);
  const uint8_t addi_ra = static_cast<uint8_t>((addi_word >> 16) & 0xFF);
  const int16_t addi_simm = static_cast<int16_t>(addi_word & 0xFFFF);
  auto eval_kind = [&](unsigned k, uint32_t m) {
    PPCRegister& d = F(ctx, m & 0xFF);
    if (k == 4) {
      d.f64 = -F(ctx, (m >> 16) & 0xFF).f64;
    } else {
      double r = 0.0;
      if (k == 0)
        r = F(ctx, (m >> 8) & 0xFF).f64 + F(ctx, (m >> 16) & 0xFF).f64;
      else if (k == 1)
        r = F(ctx, (m >> 8) & 0xFF).f64 - F(ctx, (m >> 16) & 0xFF).f64;
      else if (k == 2)
        r = F(ctx, (m >> 8) & 0xFF).f64 * F(ctx, m >> 24).f64;
      else
        r = std::fma(F(ctx, (m >> 8) & 0xFF).f64, F(ctx, m >> 24).f64, F(ctx, (m >> 16) & 0xFF).f64);
      d.f64 = static_cast<double>(static_cast<float>(r));
    }
  };
  uint64_t p64 = R(ctx, ip->ra).u64;
  uint64_t ctr = ctx->ctr.u64;
  PPCRegister* fbase = &F(ctx, ip->rd);
  uint32_t iters = 0;
  for (;;) {
    const uint32_t p32 = static_cast<uint32_t>(p64);
    for (unsigned k = 0; k < 6; ++k)
      fbase[k].f64 = static_cast<double>(
          std::bit_cast<float>(Load<uint32_t>(base, p32 + static_cast<uint32_t>(d_ld) + k * 4u)));
    eval_kind((op_kinds >> 0) & 3u, w1[0]);
    eval_kind((op_kinds >> 2) & 3u, w1[1]);
    eval_kind((op_kinds >> 4) & 3u, w1[2]);
    eval_kind((op_kinds >> 6) & 3u, w1[3]);
    eval_kind((op_kinds >> 8) & 3u, w2[0]);
    eval_kind((op_kinds >> 10) & 3u, w2[1]);
    const FpCmpBits c = DoFpCompare(ctx, meta & 7u, F(ctx, ip->rb).f64, F(ctx, ip->rc).f64);
    const unsigned shift = ((meta >> 3) & 3u) * 8u;
    const bool taken = (((c.field >> shift) & 1u) != 0) == (((meta >> 5) & 1u) != 0);
    if (!taken) {
      eval_kind((op_kinds >> 12) & 7u, w2[2]);
      eval_kind((op_kinds >> 15) & 7u, w2[3]);
      eval_kind((op_kinds >> 18) & 7u, w3[0]);
      if (meta & 0x40u) {
        const uint64_t src = (meta & 0x80u) ? 0 : R(ctx, addi_ra).u64;
        R(ctx, addi_rd).u64 = src + static_cast<uint64_t>(int64_t{addi_simm});
      }
    }
    for (unsigned k = 0; k < 6; ++k)
      Store<uint32_t>(base, p32 + static_cast<uint32_t>(d_st) + k * 4u,
                      std::bit_cast<uint32_t>(static_cast<float>(fbase[k].f64)));
    p64 += static_cast<uint64_t>(int64_t{stride});
    --ctr;
    if (static_cast<uint32_t>(ctr) == 0)
      break;
    if ((++iters & 1023u) == 0 && StopRequested(th)) [[unlikely]] {
      R(ctx, ip->ra).u64 = p64;
      ctx->ctr.u64 = ctr;
      return;
    }
  }
  R(ctx, ip->ra).u64 = p64;
  ctx->ctr.u64 = ctr;
  [[clang::musttail]] return (ip + 4)->fn(ctx, base, ip + 4, p64, th, ffwd);
}

template <Fp Op0, Fp Op1, Fp Op2, Fp Op3, Fp Op4, Fp Op5, Fp C0, Fp C1, Fp C2>
VM_HANDLER(CountedFpArrayLoop) {
  ctx->fpscr.DisableFlushMode();
  const uint8_t* raw3 = reinterpret_cast<const uint8_t*>(ip + 3);
  const int32_t d_ld = static_cast<int16_t>(ip->imm & 0xFFFF);
  const int32_t d_st = static_cast<int16_t>(ip->imm >> 16);
  int16_t stride;
  uint16_t max_end;
  std::memcpy(&stride, raw3 + 12, 2);
  std::memcpy(&max_end, raw3 + 14, 2);
  const uint64_t ctr = ctx->ctr.u64;
  const uint32_t low = static_cast<uint32_t>(ctr);
  const uint32_t chunk = (low == 0 || low > 1024u) ? 1024u : low;
  const uint64_t p64 = R(ctx, ip->ra).u64;
  const uint32_t p32 = static_cast<uint32_t>(p64);
  const uint64_t p_span = uint64_t{chunk - 1} * static_cast<uint64_t>(stride) + max_end;
  if (d_ld < 0 || d_st < 0 || stride < 0 || !IsContiguousRam(p32, p_span)) [[unlikely]] {
    [[clang::musttail]] return CountedFpArrayLoopSlow(ctx, base, ip, fwd, th, ffwd);
  }
  R(ctx, ip->ra).u64 = p64 + static_cast<uint64_t>(int64_t{stride} * static_cast<int64_t>(chunk));
  ctx->ctr.u64 = ctr - chunk;

  uint8_t* pp = Host(base, p32);
  uint32_t rem = chunk;
  auto run_fp = [&](auto tag_op, uint32_t m) {
    constexpr Fp Op = tag_op.value;
    PPCRegister& d = F(ctx, m & 0xFF);
    if constexpr (Op == Fp::kNeg) {
      d.f64 = -F(ctx, (m >> 16) & 0xFF).f64;
    } else {
      double r = 0.0;
      if constexpr (Op == Fp::kAdd)
        r = F(ctx, (m >> 8) & 0xFF).f64 + F(ctx, (m >> 16) & 0xFF).f64;
      if constexpr (Op == Fp::kSub)
        r = F(ctx, (m >> 8) & 0xFF).f64 - F(ctx, (m >> 16) & 0xFF).f64;
      if constexpr (Op == Fp::kMul)
        r = F(ctx, (m >> 8) & 0xFF).f64 * F(ctx, m >> 24).f64;
      if constexpr (Op == Fp::kMadd)
        r = std::fma(F(ctx, (m >> 8) & 0xFF).f64, F(ctx, m >> 24).f64,
                     F(ctx, (m >> 16) & 0xFF).f64);
      d.f64 = static_cast<double>(static_cast<float>(r));
    }
  };
  do {
    const int32_t ld_off = static_cast<int16_t>(ip->imm & 0xFFFF);
    PPCRegister* fbase = &F(ctx, ip->rd);
    uint8_t* ld_p = pp + ld_off;
#if defined(__aarch64__)
    {
      const float32x4_t f03 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ld_p)));
      vst1q_f64(&fbase[0].f64, vcvt_f64_f32(vget_low_f32(f03)));
      vst1q_f64(&fbase[2].f64, vcvt_high_f64_f32(f03));
      const float32x2_t f45 = vreinterpret_f32_u8(vrev32_u8(vld1_u8(ld_p + 16)));
      vst1q_f64(&fbase[4].f64, vcvt_f64_f32(f45));
    }
#else
    for (unsigned k = 0; k < 6; ++k) {
      uint32_t raw;
      std::memcpy(&raw, ld_p + k * 4, 4);
      fbase[k].f64 = static_cast<double>(std::bit_cast<float>(std::byteswap(raw)));
    }
#endif
      const uint8_t* raw1 = reinterpret_cast<const uint8_t*>(ip + 1);
      auto load_u32 = [](const uint8_t* p) -> uint32_t {
        uint32_t u;
        std::memcpy(&u, p, 4);
        return u;
      };
      run_fp(std::integral_constant<Fp, Op0>{}, load_u32(raw1 + 0));
      run_fp(std::integral_constant<Fp, Op1>{}, load_u32(raw1 + 4));
      run_fp(std::integral_constant<Fp, Op2>{}, load_u32(raw1 + 8));
      run_fp(std::integral_constant<Fp, Op3>{}, load_u32(raw1 + 12));
      run_fp(std::integral_constant<Fp, Op4>{}, load_u32(raw1 + 16));
      run_fp(std::integral_constant<Fp, Op5>{}, load_u32(raw1 + 20));
      const uint8_t meta = raw3[8];
      const FpCmpBits c = DoFpCompare(ctx, meta & 7u, F(ctx, ip->rb).f64, F(ctx, ip->rc).f64);
      const unsigned shift = ((meta >> 3) & 3u) * 8u;
      if ((((c.field >> shift) & 1u) != 0) != (((meta >> 5) & 1u) != 0)) [[unlikely]] {
        run_fp(std::integral_constant<Fp, C0>{}, load_u32(raw1 + 24));
        run_fp(std::integral_constant<Fp, C1>{}, load_u32(raw1 + 28));
        run_fp(std::integral_constant<Fp, C2>{}, load_u32(raw3 + 0));
        if (meta & 0x40u) {
          const uint32_t addi_word = load_u32(raw3 + 4);
          const uint64_t src = (meta & 0x80u) ? 0 : R(ctx, (addi_word >> 16) & 0xFF).u64;
          R(ctx, addi_word >> 24).u64 =
              src + static_cast<uint64_t>(int64_t{static_cast<int16_t>(addi_word)});
        }
      }
    const int32_t st_off = static_cast<int16_t>(ip->imm >> 16);
    uint8_t* st_p = pp + st_off;
#if defined(__aarch64__)
    {
      const float64x2_t d01 = vld1q_f64(&fbase[0].f64);
      const float64x2_t d23 = vld1q_f64(&fbase[2].f64);
      const float32x4_t f03 = vcvt_high_f32_f64(vcvt_f32_f64(d01), d23);
      vst1q_u8(st_p, vrev32q_u8(vreinterpretq_u8_f32(f03)));
      const float64x2_t d45 = vld1q_f64(&fbase[4].f64);
      const float32x2_t f45 = vcvt_f32_f64(d45);
      vst1_u8(st_p + 16, vrev32_u8(vreinterpret_u8_f32(f45)));
    }
#else
    for (unsigned k = 0; k < 6; ++k) {
      const uint32_t be =
          std::byteswap(std::bit_cast<uint32_t>(static_cast<float>(fbase[k].f64)));
      std::memcpy(st_p + k * 4, &be, 4);
    }
#endif
    int16_t st;
    std::memcpy(&st, raw3 + 12, 2);
    pp += st;
  } while (--rem);
  if (ctx->ctr.u32 == 0) {
    [[clang::musttail]] return (ip + 4)->fn(ctx, base, ip + 4, R(ctx, ip->ra).u64, th, ffwd);
  }
  if (StopRequested(th)) [[unlikely]]
    return;
  VM_GOTO(ip);
}

/** Two lfs/lfd or two stfs/stfd off one base, laid out as WordPair with FPR numbers. */
template <bool Single, bool IsStore, unsigned W, bool Plain = true>
VM_HANDLER(FpPair) {
  ctx->fpscr.DisableFlushMode();
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea0) || !IsNoMmio(ea1)) [[unlikely]]
      [[clang::musttail]] return FpPair<Single, IsStore, W, false>(ctx, base, ip, fwd, th, ffwd);
  }
  if constexpr (IsStore) {
    if constexpr (Plain) {
      if constexpr (Single) {
        const uint32_t b0 =
            std::byteswap(std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rd).f64)));
        const uint32_t b1 =
            std::byteswap(std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rc).f64)));
        std::memcpy(Host(base, ea0), &b0, 4);
        std::memcpy(Host(base, ea1), &b1, 4);
      } else {
        const uint64_t b0 = std::byteswap(F(ctx, ip->rd).u64);
        const uint64_t b1 = std::byteswap(F(ctx, ip->rc).u64);
        std::memcpy(Host(base, ea0), &b0, 8);
        std::memcpy(Host(base, ea1), &b1, 8);
      }
    } else if constexpr (Single) {
      Store<uint32_t>(base, ea0, std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rd).f64)));
      Store<uint32_t>(base, ea1, std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rc).f64)));
    } else {
      Store<uint64_t>(base, ea0, F(ctx, ip->rd).u64);
      Store<uint64_t>(base, ea1, F(ctx, ip->rc).u64);
    }
    VM_NEXT();
  } else {
    PPCRegister f0, f1;
    if constexpr (Plain) {
      if constexpr (Single) {
        uint32_t r0, r1;
        std::memcpy(&r0, Host(base, ea0), 4);
        std::memcpy(&r1, Host(base, ea1), 4);
        f0.f64 = static_cast<double>(std::bit_cast<float>(std::byteswap(r0)));
        f1.f64 = static_cast<double>(std::bit_cast<float>(std::byteswap(r1)));
      } else {
        uint64_t r0, r1;
        std::memcpy(&r0, Host(base, ea0), 8);
        std::memcpy(&r1, Host(base, ea1), 8);
        f0.u64 = std::byteswap(r0);
        f1.u64 = std::byteswap(r1);
      }
    } else if constexpr (Single) {
      f0.f64 = static_cast<double>(std::bit_cast<float>(Load<uint32_t>(base, ea0)));
      f1.f64 = static_cast<double>(std::bit_cast<float>(Load<uint32_t>(base, ea1)));
    } else {
      f0.u64 = Load<uint64_t>(base, ea0);
      f1.u64 = Load<uint64_t>(base, ea1);
    }
    F(ctx, ip->rd) = f0;
    F(ctx, ip->rc) = f1;
    VM_NEXT_FFWD(f1.f64);
  }
}

/**
 * lbz/lhz/lwz (or the update form), cmpwi/cmplwi of the loaded register, bc on a bit of that
 * field: a wide record. rd the loaded register, ra the base, rb the CR field, imm the load
 * displacement (low half) and the compare immediate (high half); the next record's imm is the
 * branch target relative to it. Forwards the loaded value.
 */
template <typename T, bool Update, bool SignedCmp, unsigned Bit, bool Sense, unsigned W,
          bool Plain = true>
VM_HANDLER(LoadCmpBranch) {
  const uint32_t ea = Gpr<W, kFwRa>(ctx, ip, fwd).u32 +
                      static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  uint64_t v;
  if constexpr (Plain) {
    // The MMIO path needs a stack frame; a separate handler keeps it off this one.
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return LoadCmpBranch<T, Update, SignedCmp, Bit, Sense, W, false>(
          ctx, base, ip, fwd, th, ffwd);
    T raw;
    std::memcpy(&raw, Host(base, ea), sizeof(T));
    if constexpr (sizeof(T) > 1)
      raw = std::byteswap(raw);
    v = raw;
  } else {
    v = Load<T>(base, ea);
  }
  R(ctx, ip->rd).u64 = v;
  if constexpr (Update)
    R(ctx, ip->ra).u32 = ea;
  bool lt, gt, eq;
  if constexpr (SignedCmp) {
    const int32_t l = static_cast<int32_t>(v), r = static_cast<int16_t>(ip->imm >> 16);
    lt = l<r, gt = l> r, eq = l == r;
  } else {
    const uint32_t l = static_cast<uint32_t>(v), r = ip->imm >> 16;
    lt = l<r, gt = l> r, eq = l == r;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, ip->rb), &field, sizeof(field));
  fwd = v;
  if ((Bit == 0 ? lt : Bit == 1 ? gt : eq) == Sense) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/**
 * Sentinel-terminated update-load scan loop (0, 1, or 2 commutative ALU ops), wide record:
 *   lbzu/lhzu/lwzu rV, disp(rP) ; cmp(l)wi crF, rV, imm ; beq/bne exit ; [op1 rD,rD,rV] ;
 *   [op2 rD,rD,rK] ; b loop
 * (or for Ops==0, also the 3-insn form lbzu/lhzu/lwzu ; cmp(l)wi ; bne/beq loop).
 * ip:   rd=rV, ra=rP, rb=crF|(signed<<4), rc=rD, imm=disp|(cmp_imm<<16).
 * ip+1: rd=rK, ra=ops|(sense_exit<<4), rb=op1|(op2<<4), imm=relative target to exit.
 */
template <typename T>
[[gnu::noinline]] VM_HANDLER(ScanAluLoopSlow) {
  const uint32_t disp = static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const bool is_signed = (ip->rb & 0x10) != 0;
  const uint32_t crf = ip->rb & 7;
  const uint32_t r_val =
      is_signed ? static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)})
                : (ip->imm >> 16);
  const unsigned ops = (ip + 1)->ra & 0xF;
  const bool sense_exit = ((ip + 1)->ra & 0x10) != 0;
  const unsigned op1 = (ip + 1)->rb & 0xF;
  const unsigned op2 = ((ip + 1)->rb >> 4) & 0xF;
  auto apply = [](unsigned k, uint64_t a, uint64_t b) -> uint64_t {
    switch (k) {
      case 0:
        return a + b;
      case 1:
        return static_cast<uint64_t>(int64_t{static_cast<int32_t>(a)} * static_cast<int32_t>(b));
      case 2:
        return a & b;
      case 3:
        return a | b;
      default:
        return a ^ b;
    }
  };
  uint32_t ea = R(ctx, ip->ra).u32;
  uint64_t acc = ops >= 1 ? R(ctx, ip->rc).u64 : 0;
  const uint64_t k = ops == 2 ? R(ctx, (ip + 1)->rd).u64 : 0;
  uint64_t v = 0;
  uint32_t iters = 0;
  for (;;) {
    ea += disp;
    v = Load<T>(base, ea);
    const bool eq = static_cast<uint32_t>(v) == r_val;
    if (eq == sense_exit)
      break;
    if (ops >= 1)
      acc = apply(op1, acc, v);
    if (ops == 2)
      acc = apply(op2, acc, k);
    if ((++iters & 1023u) == 0 && StopRequested(th)) [[unlikely]] {
      R(ctx, ip->ra).u32 = ea;
      if (ops >= 1)
        R(ctx, ip->rc).u64 = acc;
      return;
    }
  }
  R(ctx, ip->rd).u64 = v;
  R(ctx, ip->ra).u32 = ea;
  if (ops >= 1)
    R(ctx, ip->rc).u64 = acc;
  bool lt, gt, eq;
  if (is_signed) {
    const int32_t l = static_cast<int32_t>(v), r = static_cast<int32_t>(r_val);
    lt = l < r;
    gt = l > r;
    eq = l == r;
  } else {
    const uint32_t l = static_cast<uint32_t>(v), r = r_val;
    lt = l < r;
    gt = l > r;
    eq = l == r;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, crf), &field, sizeof(field));
  fwd = v;
  const VmInsn* t = Rel(ip + 1);
  VM_BRANCH(t);
}

template <typename T, unsigned Ops, Alu Op1, Alu Op2, bool SenseExit>
VM_HANDLER(ScanAluLoop) {
  const int32_t disp_s = static_cast<int16_t>(ip->imm);
  const uint32_t ea0 = static_cast<uint32_t>(R(ctx, ip->ra).u64);
  const uint32_t next_ea = ea0 + static_cast<uint32_t>(disp_s);
  if (disp_s <= 0 || disp_s > 16 ||
      !IsContiguousRam(next_ea, 1024u * static_cast<uint32_t>(disp_s))) [[unlikely]] {
    [[clang::musttail]] return ScanAluLoopSlow<T>(ctx, base, ip, fwd, th, ffwd);
  }
  const bool is_signed = (ip->rb & 0x10) != 0;
  const uint32_t r_val =
      is_signed ? static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)})
                : (ip->imm >> 16);
  uint64_t acc = Ops >= 1 ? R(ctx, ip->rc).u64 : 0;
  const uint64_t k = Ops == 2 ? R(ctx, (ip + 1)->rd).u64 : 0;
  const uint8_t* const p_start = Host(base, next_ea);
  const uint8_t* p = p_start;
  uint32_t rem = 1024u;
  uint64_t v = 0;
  do {
    T raw;
    std::memcpy(&raw, p, sizeof(T));
    if constexpr (sizeof(T) > 1)
      raw = std::byteswap(raw);
    v = raw;
    if ((static_cast<uint32_t>(v) == r_val) == SenseExit) {
      R(ctx, ip->rd).u64 = v;
      R(ctx, ip->ra).u32 = next_ea + static_cast<uint32_t>(p - p_start);
      if constexpr (Ops >= 1)
        R(ctx, ip->rc).u64 = acc;
      bool lt, gt, eq;
      if (is_signed) {
        const int32_t l = static_cast<int32_t>(v), r = static_cast<int32_t>(r_val);
        lt = l < r;
        gt = l > r;
        eq = l == r;
      } else {
        const uint32_t l = static_cast<uint32_t>(v), r = r_val;
        lt = l < r;
        gt = l > r;
        eq = l == r;
      }
      const uint32_t field =
          uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
      std::memcpy(&CR(ctx, ip->rb & 7), &field, sizeof(field));
      fwd = v;
      const VmInsn* t = Rel(ip + 1);
      VM_BRANCH(t);
    }
    if constexpr (Ops >= 1)
      acc = PairOp<Op1>(acc, v);
    if constexpr (Ops == 2)
      acc = PairOp<Op2>(acc, k);
    p += disp_s;
  } while (--rem);
  R(ctx, ip->ra).u32 =
      next_ea + static_cast<uint32_t>(p - p_start) - static_cast<uint32_t>(disp_s);
  if constexpr (Ops >= 1)
    R(ctx, ip->rc).u64 = acc;
  if (StopRequested(th)) [[unlikely]]
    return;
  [[clang::musttail]] return ScanAluLoop<T, Ops, Op1, Op2, SenseExit>(ctx, base, ip, fwd, th, ffwd);
}

/**
 * Pointer-chasing loop (wide record):
 *   lwz rP, disp(rP) ; cmp(l)wi crF, rP, imm ; bne/beq loop
 * (or beq/bne exit ; [addi rC, rC, step] ; b loop).
 * ip:   rd=rP, ra=rC (if Count), rb=crF|(signed<<4), rc=count_flag, imm=disp|(cmp_imm<<16).
 * ip+1: rd=step_lo, ra=step_hi (16-bit signed step), imm=relative target to exit.
 */
template <bool Count, bool SenseExit, bool Plain = true>
VM_HANDLER(PtrChaseLoop) {
  const uint32_t disp = static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const bool is_signed = (ip->rb & 0x10) != 0;
  const uint32_t crf = ip->rb & 7;
  const uint32_t r_val =
      is_signed ? static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)})
                : (ip->imm >> 16);
  uint32_t p = R(ctx, ip->rd).u32;
  uint64_t cnt = Count ? R(ctx, ip->ra).u64 : 0;
  uint16_t step_u16;
  std::memcpy(&step_u16, &(ip + 1)->rd, 2);
  const uint64_t step = static_cast<uint64_t>(int64_t{static_cast<int16_t>(step_u16)});
  uint32_t iters = 0;
  for (;;) {
    const uint32_t ea = p + disp;
    if constexpr (Plain) {
      if (!IsNoMmio(ea)) [[unlikely]] {
        R(ctx, ip->rd).u64 = p;
        if constexpr (Count)
          R(ctx, ip->ra).u64 = cnt;
        [[clang::musttail]] return PtrChaseLoop<Count, SenseExit, false>(ctx, base, ip, fwd, th,
                                                                         ffwd);
      }
      uint32_t raw;
      std::memcpy(&raw, Host(base, ea), 4);
      p = std::byteswap(raw);
    } else {
      p = Load<uint32_t>(base, ea);
    }
    if ((p == r_val) == SenseExit)
      break;
    if constexpr (Count)
      cnt += step;
    if ((++iters & 1023u) == 0 && StopRequested(th)) [[unlikely]] {
      R(ctx, ip->rd).u64 = p;
      if constexpr (Count)
        R(ctx, ip->ra).u64 = cnt;
      return;
    }
  }
  R(ctx, ip->rd).u64 = p;
  if constexpr (Count)
    R(ctx, ip->ra).u64 = cnt;
  bool lt, gt, eq;
  if (is_signed) {
    const int32_t l = static_cast<int32_t>(p), r = static_cast<int32_t>(r_val);
    lt = l < r;
    gt = l > r;
    eq = l == r;
  } else {
    const uint32_t l = p, r = r_val;
    lt = l < r;
    gt = l > r;
    eq = l == r;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, crf), &field, sizeof(field));
  fwd = p;
  const VmInsn* t = Rel(ip + 1);
  VM_BRANCH(t);
}

/**
 * ALU op + stw rD, disp(rP) + addi rP, rP, step + bdnz target (wide record):
 * ip:   rd=rD, ra=rA, rb=rB, rc=rP, imm=disp (low 16) | step (high 16)
 * ip+1: imm=relative target
 * Decoder guarantees rP != 0 and rP != rD.
 */
template <Alu Op, unsigned W, bool Plain = true>
VM_HANDLER(AluStoreStepBdnz) {
  const uint64_t p = R(ctx, ip->rc).u64;
  const uint32_t ea =
      static_cast<uint32_t>(p) + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return AluStoreStepBdnz<Op, W, false>(ctx, base, ip, fwd, th, ffwd);
  }
  const uint64_t v = PairOp<Op>(Gpr<W, kFwRa>(ctx, ip, fwd).u64, Gpr<W, kFwRb>(ctx, ip, fwd).u64);
  R(ctx, ip->rd).u64 = v;
  if constexpr (Plain) {
    const uint32_t be = std::byteswap(static_cast<uint32_t>(v));
    std::memcpy(Host(base, ea), &be, 4);
  } else {
    Store<uint32_t>(base, ea, static_cast<uint32_t>(v));
  }
  const uint64_t step = static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm >> 16)});
  const uint64_t np = p + step;
  R(ctx, ip->rc).u64 = np;
  fwd = np;
  --ctx->ctr.u64;
  if (ctx->ctr.u32 != 0) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/**
 * If conversion of cmp(l)w(i) crF ; bc on a bit of crF to pc + 8 ; addi or li rD: the compare,
 * then rD = taken ? rD : rA + simm (0 + simm for li), with no host branch. rd, ra, rb|rc as for
 * Cmp; imm the simm (low half), rD's slot (bits 16-23) and rA's slot (bits 24-31).
 */
template <typename T, bool Imm, unsigned Bit, bool Sense, bool Li, unsigned W>
VM_HANDLER(CmpSkipAddi) {
  const CmpBits c = DoCompare<T, Imm, W>(ctx, ip, fwd);
  const bool taken = (Bit == 0 ? c.lt : Bit == 1 ? c.gt : c.eq) == Sense;
  const uint32_t imm = ip->imm;
  PPCRegister& d = R(ctx, (imm >> 16) & 0xFF);
  const uint64_t old_v = d.u64;
  const uint64_t src = Li ? 0 : R(ctx, imm >> 24).u64;
  uint64_t new_v = src + static_cast<uint64_t>(int64_t{static_cast<int16_t>(imm)});
  // Force both operands materialized so the compiler emits a branchless csel.
  asm("" : "+r"(new_v));
  const uint64_t v = taken ? old_v : new_v;
  d.u64 = v;
  VM_NEXT_FWD(v);
}

/**
 * addi rD,rA,simm ; cmp(l)wi crF,rD,imm ; bc on a bit of crF: wide record.
 * rd rD, ra rA, rb crF, imm = simm (low 16) | cmp_imm (high 16); ip+1 holds relative target.
 */
template <bool SignedCmp, unsigned Bit, bool Sense, unsigned W>
VM_HANDLER(AddiCmpBranch) {
  const uint64_t v =
      Gpr<W, kFwRa>(ctx, ip, fwd).u64 + static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm)});
  R(ctx, ip->rd).u64 = v;
  bool lt, gt, eq;
  if constexpr (SignedCmp) {
    const int32_t l = static_cast<int32_t>(v), r = static_cast<int16_t>(ip->imm >> 16);
    lt = l < r;
    gt = l > r;
    eq = l == r;
  } else {
    const uint32_t l = static_cast<uint32_t>(v), r = ip->imm >> 16;
    lt = l < r;
    gt = l > r;
    eq = l == r;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, ip->rb), &field, sizeof(field));
  fwd = v;
  if ((Bit == 0 ? lt : Bit == 1 ? gt : eq) == Sense) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/** Two consecutive mr (or rD,rS,rS): rd=d0, ra=s0, rb=d1, rc=s1. Handles s1 == d0 aliasing. */
template <unsigned W>
VM_HANDLER(MrPair) {
  const uint64_t v0 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  R(ctx, ip->rd).u64 = v0;
  const uint64_t v1 = ip->rc == ip->rd ? v0 : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  R(ctx, ip->rb).u64 = v1;
  VM_NEXT_FWD(v1);
}

/** MrPair fused with SetLr (imm = return pc), used immediately before an inlined leaf call. */
template <unsigned W>
VM_HANDLER(MrPairSetLr) {
  ctx->lr = ip->imm;
  const uint64_t v0 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  R(ctx, ip->rd).u64 = v0;
  const uint64_t v1 = ip->rc == ip->rd ? v0 : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  R(ctx, ip->rb).u64 = v1;
  VM_NEXT_FWD(v1);
}

/**
 * 2-insn branchless if-conversion (wide record):
 *   cmp(l)w(i) crF ; bc crF, +12 ; addi/li rD1, rS1, simm ; op2 rD2, rX, rY
 * ip:   rd=crF, ra=rA, rb=rB (or rb|rc=cmp_imm), imm=simm16 | rD1<<16 | rS1<<24
 * ip+1: rd=rD2, ra=rX, rb=rY, rc=(1<<bit) | (sense<<3) | (li<<4)
 */
template <typename T, bool Imm, Alu Op2, unsigned W>
VM_HANDLER(CmpSkipAddiAlu) {
  const CmpBits c = DoCompare<T, Imm, W>(ctx, ip, fwd);
  const VmInsn* n = ip + 1;
  const uint8_t flags = n->rc;
  const bool taken = (((c.field >> (flags & 0x1Fu)) & 1u) != 0) == (((flags >> 5) & 1u) != 0);
  const uint32_t imm = ip->imm;
  PPCRegister& d1 = R(ctx, (imm >> 16) & 0xFF);
  const uint64_t old1 = d1.u64;
  const uint64_t src1 = (flags & 0x40u) ? 0 : R(ctx, imm >> 24).u64;
  uint64_t new1 = src1 + static_cast<uint64_t>(int64_t{static_cast<int16_t>(imm)});
  asm("" : "+r"(new1));
  d1.u64 = taken ? old1 : new1;
  PPCRegister& d2 = R(ctx, n->rd);
  const uint64_t old2 = d2.u64;
  uint64_t new2 = PairOp<Op2>(R(ctx, n->ra).u64, R(ctx, n->rb).u64);
  asm("" : "+r"(new2));
  const uint64_t v2 = taken ? old2 : new2;
  d2.u64 = v2;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, v2, th, ffwd);
}

/**
 * mr rM, rS ; addi rD, rA, simm ; cmp(l)wi crF, rD, cmp_imm ; bc crF, target (wide record):
 * ip:   rd=rD, ra=rA, rb=crF, rc=rS, imm=simm16 | (cmp_imm<<16)
 * ip+1: rd=rM, ra=(bit*8) | (sense<<5), imm=relative target
 */
template <bool SignedCmp, unsigned W>
VM_HANDLER(MrAddiCmpBranch) {
  const VmInsn* n = ip + 1;
  const uint64_t mv = Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  R(ctx, n->rd).u64 = mv;
  const uint64_t v =
      R(ctx, ip->ra).u64 + static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm)});
  R(ctx, ip->rd).u64 = v;
  bool lt, gt, eq;
  if constexpr (SignedCmp) {
    const int32_t l = static_cast<int32_t>(v), r = static_cast<int16_t>(ip->imm >> 16);
    lt = l < r;
    gt = l > r;
    eq = l == r;
  } else {
    const uint32_t l = static_cast<uint32_t>(v), r = ip->imm >> 16;
    lt = l < r;
    gt = l > r;
    eq = l == r;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, ip->rb), &field, sizeof(field));
  fwd = v;
  const uint8_t flags = n->ra;
  if ((((field >> (flags & 0x1Fu)) & 1u) != 0) == (((flags >> 5) & 1u) != 0)) {
    const VmInsn* t = Rel(n);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/** srawi rT,rS,sh (no Rc) then add/or/xor/and rD,rX,rT: rd=rD, ra=rT, rb=rS, rc=rX, imm=sh. */
template <Alu Op, unsigned W>
VM_HANDLER(SrawiAlu) {
  const PPCRegister s = Gpr<W, kFwRb>(ctx, ip, fwd);
  const uint32_t sh = ip->imm;
  ctx->xer.ca = (s.s32 < 0) & ((s.u32 & ((1u << sh) - 1)) != 0);
  const uint64_t t = static_cast<uint64_t>(int64_t{s.s32 >> sh});
  R(ctx, ip->ra).u64 = t;
  const uint64_t x = ip->rc == ip->ra ? t : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  uint64_t r = 0;
  if constexpr (Op == Alu::kAdd)
    r = x + t;
  if constexpr (Op == Alu::kOr)
    r = x | t;
  if constexpr (Op == Alu::kXor)
    r = x ^ t;
  if constexpr (Op == Alu::kAnd)
    r = x & t;
  R(ctx, ip->rd).u64 = r;
  VM_NEXT_FWD(r);
}

/**
 * rlwinm rT1,rS,sh1,mask ; op1 rD,rX,rT1 ; srawi rT2,rD,sh2 ; op2 rD,rD,rT2 (wide 2-record):
 * ip:   rd=rD, ra=rS, rb=rX, rc=sh1, imm=mask1
 * ip+1: rd=rT1, ra=rT2, rb=sh2, imm=ca_mask2 ((1u<<sh2)-1)
 * Decoder guarantees rT1 != rX, rT1 != rD, rT2 != rD.
 */
template <Alu Op1, Alu Op2, unsigned W>
VM_HANDLER(RotateAluSrawiAlu) {
  const VmInsn* n = ip + 1;
  const PPCRegister s = Gpr<W, kFwRa>(ctx, ip, fwd);
  const uint64_t t1 = __builtin_rotateleft64(s.u32 | (s.u64 << 32), ip->rc) & ip->imm;
  R(ctx, n->rd).u64 = t1;
  const uint64_t d1 = PairOp<Op1>(Gpr<W, kFwRb>(ctx, ip, fwd).u64, t1);
  const int32_t d1s = static_cast<int32_t>(d1);
  ctx->xer.ca = (d1s < 0) & ((static_cast<uint32_t>(d1) & n->imm) != 0);
  const uint64_t t2 = static_cast<uint64_t>(int64_t{d1s >> n->rb});
  R(ctx, n->ra).u64 = t2;
  const uint64_t r = PairOp<Op2>(d1, t2);
  R(ctx, ip->rd).u64 = r;
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, r, th, ffwd);
}

/** fcmpu/fcmpo then bc on a bit of the same field: rd CR field, ra frA, rb frB, imm target. */
template <unsigned Bit, bool Sense, unsigned W>
VM_HANDLER(FcmpBranch) {
  ctx->fpscr.DisableFlushMode();
  const FpCmpBits c =
      DoFpCompare(ctx, ip->rd, Fpr<W, kFwRa>(ctx, ip, ffwd).f64, Fpr<W, kFwRb>(ctx, ip, ffwd).f64);
  const bool bit = Bit == 0 ? c.lt : Bit == 1 ? c.gt : Bit == 2 ? c.eq : c.un;
  if (bit == Sense) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

// ---------------------------------------------------------------------------------------------
// Wave 5 superinstructions: 64-bit prologue/epilogue, real-game counted loops, hot pairs/triples

/** Two ld or two std off one base: rd, rc regs, ra base, imm d0|(d1<<16). */
template <bool IsStore, unsigned W, bool Plain = true>
VM_HANDLER(DwordPair) {
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea0) || !IsNoMmio(ea1)) [[unlikely]]
      [[clang::musttail]] return DwordPair<IsStore, W, false>(ctx, base, ip, fwd, th, ffwd);
  }
  if constexpr (IsStore) {
    if constexpr (Plain) {
      const uint64_t v0 = std::byteswap(R(ctx, ip->rd).u64);
      const uint64_t v1 = std::byteswap(R(ctx, ip->rc).u64);
      std::memcpy(Host(base, ea0), &v0, 8);
      std::memcpy(Host(base, ea1), &v1, 8);
    } else {
      Store<uint64_t>(base, ea0, R(ctx, ip->rd).u64);
      Store<uint64_t>(base, ea1, R(ctx, ip->rc).u64);
    }
    VM_NEXT();
  } else {
    uint64_t v0, v1;
    if constexpr (Plain) {
      std::memcpy(&v0, Host(base, ea0), 8);
      std::memcpy(&v1, Host(base, ea1), 8);
      v0 = std::byteswap(v0);
      v1 = std::byteswap(v1);
    } else {
      v0 = Load<uint64_t>(base, ea0);
      v1 = Load<uint64_t>(base, ea1);
    }
    R(ctx, ip->rd).u64 = v0;
    R(ctx, ip->rc).u64 = v1;
    VM_NEXT_FWD(v1);
  }
}

/**
 * Contiguous block of N (3..18) ld or std off one base for consecutive GPRs first..first+N-1
 * (first >= 4 so GprSlot(k) == k) at displacements d0, d0+8, ..., d0+(N-1)*8:
 * rd=first, ra=base_slot, rb=N, imm=d0.
 */
template <bool IsStore>
[[gnu::noinline]] VM_HANDLER(DwordBlockSlow) {
  const uint32_t a = R(ctx, ip->ra).u32;
  const uint32_t base_ea = a + ip->imm;
  const uint32_t first = ip->rd, n = ip->rb;
  uint64_t last = fwd;
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t ea = base_ea + k * 8u;
    if constexpr (IsStore) {
      Store<uint64_t>(base, ea, R(ctx, first + k).u64);
    } else {
      last = Load<uint64_t>(base, ea);
      R(ctx, first + k).u64 = last;
    }
  }
  if constexpr (IsStore)
    VM_NEXT();
  else
    VM_NEXT_FWD(last);
}

template <bool IsStore, unsigned W>
VM_HANDLER(DwordBlock) {
  const uint32_t ea = Gpr<W, kFwRa>(ctx, ip, fwd).u32 + ip->imm;
  const uint32_t n = ip->rb;
  if (!IsContiguousRam(ea, uint64_t{n} * 8u)) [[unlikely]]
    [[clang::musttail]] return DwordBlockSlow<IsStore>(ctx, base, ip, fwd, th, ffwd);
  uint8_t* mem = Host(base, ea);
  PPCRegister* regs = &R(ctx, ip->rd);
  if constexpr (IsStore) {
    uint32_t k = 0;
#if defined(__aarch64__)
    for (; k + 2 <= n; k += 2) {
      const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(&regs[k]));
      vst1q_u8(mem + k * 8u, vrev64q_u8(v));
    }
#endif
    for (; k < n; ++k) {
      const uint64_t be = std::byteswap(regs[k].u64);
      std::memcpy(mem + k * 8u, &be, 8);
    }
    VM_NEXT();
  } else {
    uint32_t k = 0;
#if defined(__aarch64__)
    for (; k + 2 <= n; k += 2) {
      const uint8x16_t v = vld1q_u8(mem + k * 8u);
      vst1q_u8(reinterpret_cast<uint8_t*>(&regs[k]), vrev64q_u8(v));
    }
#endif
    for (; k < n; ++k) {
      uint64_t raw;
      std::memcpy(&raw, mem + k * 8u, 8);
      regs[k].u64 = std::byteswap(raw);
    }
    VM_NEXT_FWD(regs[n - 1].u64);
  }
}

/** Inline prologue: mflr rX ; stw rX, d1(r1) ; stwu r1, d2(r1). rd=rX, imm=d1(i16)|(d2<<16). */
template <bool Plain = true>
VM_HANDLER(MflrStwStwu) {
  const uint32_t r1 = R(ctx, GprSlot(1)).u32;
  const uint32_t ea1 = r1 + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea2 = r1 + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  if constexpr (Plain) {
    if (!IsNoMmio(ea1) || !IsNoMmio(ea2)) [[unlikely]]
      [[clang::musttail]] return MflrStwStwu<false>(ctx, base, ip, fwd, th, ffwd);
    const uint64_t lr = ctx->lr;
    R(ctx, ip->rd).u64 = lr;
    const uint32_t be_lr = std::byteswap(static_cast<uint32_t>(lr));
    const uint32_t be_r1 = std::byteswap(r1);
    std::memcpy(Host(base, ea1), &be_lr, 4);
    std::memcpy(Host(base, ea2), &be_r1, 4);
  } else {
    const uint64_t lr = ctx->lr;
    R(ctx, ip->rd).u64 = lr;
    Store<uint32_t>(base, ea1, static_cast<uint32_t>(lr));
    Store<uint32_t>(base, ea2, r1);
  }
  R(ctx, GprSlot(1)).u32 = ea2;
  VM_NEXT();
}

/** Inline epilogue: [addi r1,r1,frame ;] lwz rX,d(r1) ; mtlr rX ; blr. rd=rX, imm=d|(frame<<16). */
template <bool HasAddi, bool Plain = true>
VM_HANDLER(EpilogueLwzMtlrBlr) {
  uint64_t sp = R(ctx, GprSlot(1)).u64;
  const uint64_t new_sp =
      HasAddi ? (sp + static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm >> 16)})) : sp;
  const uint32_t ea =
      static_cast<uint32_t>(new_sp) + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  uint64_t v;
  if constexpr (Plain) {
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return EpilogueLwzMtlrBlr<HasAddi, false>(ctx, base, ip, fwd, th, ffwd);
    uint32_t raw;
    std::memcpy(&raw, Host(base, ea), 4);
    v = std::byteswap(raw);
  } else {
    v = Load<uint32_t>(base, ea);
  }
  if constexpr (HasAddi)
    R(ctx, GprSlot(1)).u64 = new_sp;
  R(ctx, ip->rd).u64 = v;
  ctx->lr = v;
  VM_RETURN();
}

/** mtlr rX ; blr: ra=rX. */
template <unsigned W>
VM_HANDLER(MtlrBlr) {
  const uint64_t v = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  ctx->lr = v;
  VM_RETURN();
}

/**
 * Counted word-fill loop (XDK memset inner loop):
 *   K consecutive `stw rS, (d0 + 4*k)(rA)` (K=1,2,4) ; addi rA, rA, 4*K ; bdnz loop
 * rd=rS, ra=rA, imm=d0 (signed 32). Runs 4096-iter chunks at native memory speed.
 */
template <unsigned K>
[[gnu::noinline]] VM_HANDLER(CountedWordFillLoopSlow) {
  const uint32_t val = R(ctx, ip->rd).u32;
  uint64_t p64 = R(ctx, ip->ra).u64;
  const uint32_t d0 = ip->imm;
  uint64_t ctr = ctx->ctr.u64;
  uint32_t iters = 0;
  for (;;) {
    const uint32_t ea = static_cast<uint32_t>(p64) + d0;
    for (unsigned k = 0; k < K; ++k)
      Store<uint32_t>(base, ea + k * 4u, val);
    p64 += K * 4u;
    --ctr;
    if (static_cast<uint32_t>(ctr) == 0)
      break;
    if ((++iters & 1023u) == 0 && StopRequested(th)) [[unlikely]] {
      R(ctx, ip->ra).u64 = p64;
      ctx->ctr.u64 = ctr;
      return;
    }
  }
  R(ctx, ip->ra).u64 = p64;
  ctx->ctr.u64 = ctr;
  VM_NEXT_FWD(p64);
}

template <unsigned K>
VM_HANDLER(CountedWordFillLoop) {
  const uint64_t ctr = ctx->ctr.u64;
  const uint32_t low = static_cast<uint32_t>(ctr);
  const uint32_t chunk = (low == 0 || low > 4096u) ? 4096u : low;
  const uint64_t p64 = R(ctx, ip->ra).u64;
  const uint32_t ea = static_cast<uint32_t>(p64) + ip->imm;
  const uint64_t bytes = uint64_t{chunk} * (K * 4u);
  if (!IsContiguousRam(ea, bytes)) [[unlikely]]
    [[clang::musttail]] return CountedWordFillLoopSlow<K>(ctx, base, ip, fwd, th, ffwd);
  const uint32_t be = std::byteswap(R(ctx, ip->rd).u32);
  uint8_t* p = Host(base, ea);
  const uint64_t be64 = uint64_t{be} | (uint64_t{be} << 32);
  if constexpr (K == 4) {
#if defined(__aarch64__)
    const uint32x4_t v = vdupq_n_u32(be);
    for (uint32_t i = 0; i < chunk; ++i, p += 16)
      vst1q_u8(p, vreinterpretq_u8_u32(v));
#else
    for (uint32_t i = 0; i < chunk; ++i, p += 16) {
      std::memcpy(p, &be64, 8);
      std::memcpy(p + 8, &be64, 8);
    }
#endif
  } else if constexpr (K == 2) {
    for (uint32_t i = 0; i < chunk; ++i, p += 8)
      std::memcpy(p, &be64, 8);
  } else {
    for (uint32_t i = 0; i < chunk; ++i, p += 4)
      std::memcpy(p, &be, 4);
  }
  const uint64_t new_p64 = p64 + bytes;
  R(ctx, ip->ra).u64 = new_p64;
  ctx->ctr.u64 = ctr - chunk;
  if (ctx->ctr.u32 == 0)
    VM_NEXT_FWD(new_p64);
  if (StopRequested(th)) [[unlikely]]
    return;
  VM_GOTO(ip);
}

/**
 * Counted update-load + update-store copy loop:
 *   lfsu fD, d0(rA) ; stfsu fD, d1(rB) ; bdnz loop   (IsFp=true, T=uint32_t)
 *   lbzu/lhzu/lwzu rD, d0(rA) ; stbu/sthu/stwu rD, d1(rB) ; bdnz loop (IsFp=false)
 * rd=fD/rD, ra=rA, rb=rB, imm=d0(i16)|(d1<<16).
 */
template <bool IsFp, typename T>
[[gnu::noinline]] VM_HANDLER(CountedUpdateCopyLoopSlow) {
  if constexpr (IsFp)
    ctx->fpscr.DisableFlushMode();
  const uint32_t d0 = static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t d1 = static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  uint32_t a = R(ctx, ip->ra).u32;
  uint32_t b = R(ctx, ip->rb).u32;
  uint64_t ctr = ctx->ctr.u64;
  uint32_t iters = 0;
  double last_f = 0.0;
  uint64_t last_i = 0;
  for (;;) {
    a += d0;
    b += d1;
    if constexpr (IsFp) {
      last_f = static_cast<double>(std::bit_cast<float>(Load<uint32_t>(base, a)));
      Store<uint32_t>(base, b, std::bit_cast<uint32_t>(static_cast<float>(last_f)));
    } else {
      const T v = Load<T>(base, a);
      last_i = v;
      Store<T>(base, b, v);
    }
    --ctr;
    if (static_cast<uint32_t>(ctr) == 0)
      break;
    if ((++iters & 1023u) == 0 && StopRequested(th)) [[unlikely]] {
      if constexpr (IsFp)
        F(ctx, ip->rd).f64 = last_f;
      else
        R(ctx, ip->rd).u64 = last_i;
      R(ctx, ip->ra).u32 = a;
      R(ctx, ip->rb).u32 = b;
      ctx->ctr.u64 = ctr;
      return;
    }
  }
  R(ctx, ip->ra).u32 = a;
  R(ctx, ip->rb).u32 = b;
  ctx->ctr.u64 = ctr;
  if constexpr (IsFp) {
    F(ctx, ip->rd).f64 = last_f;
    VM_NEXT_FFWD(last_f);
  } else {
    R(ctx, ip->rd).u64 = last_i;
    VM_NEXT_FWD(last_i);
  }
}

template <bool IsFp, typename T>
VM_HANDLER(CountedUpdateCopyLoop) {
  if constexpr (IsFp)
    ctx->fpscr.DisableFlushMode();
  const int32_t d0 = static_cast<int16_t>(ip->imm);
  const int32_t d1 = static_cast<int16_t>(ip->imm >> 16);
  const uint64_t ctr = ctx->ctr.u64;
  const uint32_t low = static_cast<uint32_t>(ctr);
  const uint32_t chunk = (low == 0 || low > 1024u) ? 1024u : low;
  const uint32_t a0 = R(ctx, ip->ra).u32;
  const uint32_t b0 = R(ctx, ip->rb).u32;
  const uint32_t src_ea = a0 + static_cast<uint32_t>(d0);
  const uint32_t dst_ea = b0 + static_cast<uint32_t>(d1);
  if (d0 <= 0 || d1 <= 0 ||
      !IsContiguousRam(src_ea, uint64_t{chunk - 1} * static_cast<uint64_t>(d0) + sizeof(T)) ||
      !IsContiguousRam(dst_ea, uint64_t{chunk - 1} * static_cast<uint64_t>(d1) + sizeof(T)))
      [[unlikely]] {
    [[clang::musttail]] return CountedUpdateCopyLoopSlow<IsFp, T>(ctx, base, ip, fwd, th, ffwd);
  }
  const uint8_t* sp = Host(base, src_ea);
  uint8_t* dp = Host(base, dst_ea);
  double last_f = 0.0;
  uint64_t last_i = 0;
  uint32_t rem = chunk;
  do {
    if constexpr (IsFp) {
      uint32_t raw;
      std::memcpy(&raw, sp, 4);
      last_f = static_cast<double>(std::bit_cast<float>(std::byteswap(raw)));
      const uint32_t out = std::byteswap(std::bit_cast<uint32_t>(static_cast<float>(last_f)));
      std::memcpy(dp, &out, 4);
    } else {
      T raw;
      std::memcpy(&raw, sp, sizeof(T));
      std::memcpy(dp, &raw, sizeof(T));
      if constexpr (sizeof(T) > 1)
        last_i = std::byteswap(raw);
      else
        last_i = raw;
    }
    sp += d0;
    dp += d1;
  } while (--rem);
  R(ctx, ip->ra).u32 = a0 + static_cast<uint32_t>(d0) * chunk;
  R(ctx, ip->rb).u32 = b0 + static_cast<uint32_t>(d1) * chunk;
  ctx->ctr.u64 = ctr - chunk;
  if constexpr (IsFp)
    F(ctx, ip->rd).f64 = last_f;
  else
    R(ctx, ip->rd).u64 = last_i;
  if (ctx->ctr.u32 == 0) {
    if constexpr (IsFp)
      VM_NEXT_FFWD(last_f);
    else
      VM_NEXT_FWD(last_i);
  }
  if (StopRequested(th)) [[unlikely]]
    return;
  VM_GOTO(ip);
}

/**
 * Post-increment sentinel scan loop (e.g. UTF-16 wcslen / strlen without update-load):
 *   lbz/lhz/lwz rV, d(rP) ; addi rP, rP, step ; cmp(l)wi crF, rV, imm ; bne/beq loop (wide 2-rec)
 * ip:   rd=rV, ra=rP, rb=crF|(signed<<4), rc=sense_exit, imm=step(i16)|(cmp_imm<<16)
 * ip+1: rd=disp_lo, ra=disp_hi (signed 16-bit load displacement)
 */
template <typename T>
[[gnu::noinline]] VM_HANDLER(ScanStepLoopSlow) {
  const int16_t step_s = static_cast<int16_t>(ip->imm);
  uint16_t d_u16;
  std::memcpy(&d_u16, &(ip + 1)->rd, 2);
  const uint32_t disp = static_cast<uint32_t>(int32_t{static_cast<int16_t>(d_u16)});
  const bool is_signed = (ip->rb & 0x10) != 0;
  const uint32_t crf = ip->rb & 7;
  const bool sense_exit = ip->rc != 0;
  const uint32_t r_val =
      is_signed ? static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)})
                : (ip->imm >> 16);
  uint64_t p64 = R(ctx, ip->ra).u64;
  uint64_t v = 0;
  uint32_t iters = 0;
  for (;;) {
    v = Load<T>(base, static_cast<uint32_t>(p64) + disp);
    p64 += static_cast<uint64_t>(int64_t{step_s});
    if ((static_cast<uint32_t>(v) == r_val) == sense_exit)
      break;
    if ((++iters & 1023u) == 0 && StopRequested(th)) [[unlikely]] {
      R(ctx, ip->rd).u64 = v;
      R(ctx, ip->ra).u64 = p64;
      return;
    }
  }
  R(ctx, ip->rd).u64 = v;
  R(ctx, ip->ra).u64 = p64;
  bool lt, gt, eq;
  if (is_signed) {
    const int32_t l = static_cast<int32_t>(v), r = static_cast<int32_t>(r_val);
    lt = l < r;
    gt = l > r;
    eq = l == r;
  } else {
    const uint32_t l = static_cast<uint32_t>(v), r = r_val;
    lt = l < r;
    gt = l > r;
    eq = l == r;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, crf), &field, sizeof(field));
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, p64, th, ffwd);
}

template <typename T, bool SenseExit>
VM_HANDLER(ScanStepLoop) {
  const int32_t step_s = static_cast<int16_t>(ip->imm);
  uint16_t d_u16;
  std::memcpy(&d_u16, &(ip + 1)->rd, 2);
  const int32_t disp_s = static_cast<int16_t>(d_u16);
  const uint64_t p64 = R(ctx, ip->ra).u64;
  const uint32_t ea0 = static_cast<uint32_t>(p64) + static_cast<uint32_t>(disp_s);
  if (step_s <= 0 || step_s > 16 ||
      !IsContiguousRam(ea0, 1024u * static_cast<uint32_t>(step_s))) [[unlikely]] {
    [[clang::musttail]] return ScanStepLoopSlow<T>(ctx, base, ip, fwd, th, ffwd);
  }
  const bool is_signed = (ip->rb & 0x10) != 0;
  const uint32_t r_val =
      is_signed ? static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)})
                : (ip->imm >> 16);
  const uint8_t* const p_start = Host(base, ea0);
  const uint8_t* p = p_start;
  uint32_t rem = 1024u;
  uint64_t v = 0;
  do {
    T raw;
    std::memcpy(&raw, p, sizeof(T));
    if constexpr (sizeof(T) > 1)
      raw = std::byteswap(raw);
    v = raw;
    p += step_s;
    if ((static_cast<uint32_t>(v) == r_val) == SenseExit) {
      const uint64_t new_p64 = p64 + static_cast<uint64_t>(p - p_start);
      R(ctx, ip->rd).u64 = v;
      R(ctx, ip->ra).u64 = new_p64;
      bool lt, gt, eq;
      if (is_signed) {
        const int32_t l = static_cast<int32_t>(v), r = static_cast<int32_t>(r_val);
        lt = l < r;
        gt = l > r;
        eq = l == r;
      } else {
        const uint32_t l = static_cast<uint32_t>(v), r = r_val;
        lt = l < r;
        gt = l > r;
        eq = l == r;
      }
      const uint32_t field =
          uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
      std::memcpy(&CR(ctx, ip->rb & 7), &field, sizeof(field));
      [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, new_p64, th, ffwd);
    }
  } while (--rem);
  R(ctx, ip->ra).u64 = p64 + static_cast<uint64_t>(p - p_start);
  if (StopRequested(th)) [[unlikely]] {
    R(ctx, ip->rd).u64 = v;
    return;
  }
  VM_GOTO(ip);
}

/** addic. rD,rA,simm16 ; bc cr0, target: rd=rD, ra=rA, rb|rc=simm16, imm=rel_target. */
template <unsigned Bit, bool Sense, unsigned W>
VM_HANDLER(AddicRcBranch) {
  const PPCRegister a = Gpr<W, kFwRa>(ctx, ip, fwd);
  const int32_t simm = Packed16(ip);
  const uint32_t uimm = static_cast<uint32_t>(simm);
  ctx->xer.ca = a.u32 > ~uimm;
  const uint64_t v = a.u64 + static_cast<uint64_t>(int64_t{simm});
  R(ctx, ip->rd).u64 = v;
  const int32_t sv = static_cast<int32_t>(v);
  const bool lt = sv < 0, gt = sv > 0, eq = sv == 0;
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&ctx->cr0, &field, sizeof(field));
  fwd = v;
  if ((Bit == 0 ? lt : Bit == 1 ? gt : eq) == Sense) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

/** andi. rA,rS,uimm16 ; bc cr0, target: rd=rA, ra=rS, rb|rc=uimm16, imm=rel_target. */
template <unsigned Bit, bool Sense, unsigned W>
VM_HANDLER(AndiRcBranch) {
  const uint64_t v = Gpr<W, kFwRa>(ctx, ip, fwd).u64 & uint64_t{PackedU16(ip)};
  R(ctx, ip->rd).u64 = v;
  const int32_t sv = static_cast<int32_t>(v);
  const bool lt = sv < 0, gt = sv > 0, eq = sv == 0;
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&ctx->cr0, &field, sizeof(field));
  fwd = v;
  if ((Bit == 0 ? lt : Bit == 1 ? gt : eq) == Sense) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

/** add./subf./and./or.(mr.) ; bc cr0, target: rd=rD, ra=rA, rb=rB, rc=(bit*8)|(sense<<5), imm=rel. */
template <Alu Op, unsigned W>
VM_HANDLER(AluDotBranch) {
  const uint64_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  const uint64_t b = Gpr<W, kFwRb>(ctx, ip, fwd).u64;
  uint64_t v = 0;
  if constexpr (Op == Alu::kAdd)
    v = a + b;
  if constexpr (Op == Alu::kSubf)
    v = b - a;
  if constexpr (Op == Alu::kAnd)
    v = a & b;
  if constexpr (Op == Alu::kOr)
    v = a | b;
  R(ctx, ip->rd).u64 = v;
  const int32_t sv = static_cast<int32_t>(v);
  const uint32_t field = uint32_t{sv < 0} | (uint32_t{sv > 0} << 8) | (uint32_t{sv == 0} << 16) |
                         (uint32_t{ctx->xer.so} << 24);
  std::memcpy(&ctx->cr0, &field, sizeof(field));
  fwd = v;
  const uint8_t flags = ip->rc;
  if ((((field >> (flags & 0x1Fu)) & 1u) != 0) == (((flags >> 5) & 1u) != 0)) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
  VM_NEXT();
}

/** rlwinm. rA,rS,sh,mb,me ; bc cr0, target (wide 2-rec): ip rd=rA,ra=rS,rb=sh,rc=flags,imm=mask; ip+1 imm=rel. */
template <bool Wrap, unsigned W>
VM_HANDLER(RlwDotBranch) {
  const PPCRegister a = Gpr<W, kFwRa>(ctx, ip, fwd);
  const uint64_t mask = uint64_t{ip->imm} | (Wrap ? 0xFFFFFFFF00000000ull : 0);
  const uint64_t v = __builtin_rotateleft64(a.u32 | (a.u64 << 32), ip->rb) & mask;
  R(ctx, ip->rd).u64 = v;
  const int32_t sv = static_cast<int32_t>(v);
  const uint32_t field = uint32_t{sv < 0} | (uint32_t{sv > 0} << 8) | (uint32_t{sv == 0} << 16) |
                         (uint32_t{ctx->xer.so} << 24);
  std::memcpy(&ctx->cr0, &field, sizeof(field));
  fwd = v;
  const uint8_t flags = ip->rc;
  if ((((field >> (flags & 0x1Fu)) & 1u) != 0) == (((flags >> 5) & 1u) != 0)) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/**
 * rlwinm rT,rS,sh,mb,me (no wrap) ; cmp(l)wi crF,rT,imm ; bc crF, target (wide 2-rec):
 * ip:   rd=rT, ra=rS, rb=sh, rc=crF|(bit<<3)|(sense<<5), imm=mask32
 * ip+1: rb|rc=cmp_imm16, imm=rel_target
 */
template <bool SignedCmp, unsigned W>
VM_HANDLER(RotateCmpBranch) {
  const PPCRegister a = Gpr<W, kFwRa>(ctx, ip, fwd);
  const uint64_t v = __builtin_rotateleft64(a.u32 | (a.u64 << 32), ip->rb) & ip->imm;
  R(ctx, ip->rd).u64 = v;
  const VmInsn* n = ip + 1;
  bool lt, gt, eq;
  if constexpr (SignedCmp) {
    const int32_t l = static_cast<int32_t>(v), r = Packed16(n);
    lt = l < r;
    gt = l > r;
    eq = l == r;
  } else {
    const uint32_t l = static_cast<uint32_t>(v), r = PackedU16(n);
    lt = l < r;
    gt = l > r;
    eq = l == r;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  const uint8_t meta = ip->rc;
  std::memcpy(&CR(ctx, meta & 7u), &field, sizeof(field));
  fwd = v;
  const unsigned shift = ((meta >> 3) & 3u) * 8u;
  if ((((field >> shift) & 1u) != 0) == (((meta >> 5) & 1u) != 0)) {
    const VmInsn* t = Rel(n);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/** Two consecutive addi/li in one 16-byte record: rd=d0, ra=a0, rb=d1, rc=a1, imm=simm0|(simm1<<16). */
template <bool Li0, bool Li1, unsigned W>
VM_HANDLER(AddiPair) {
  const uint64_t s0 = Li0 ? 0ull : Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  const uint64_t v0 = s0 + static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm)});
  R(ctx, ip->rd).u64 = v0;
  const uint64_t s1 =
      Li1 ? 0ull : (ip->rc == ip->rd ? v0 : Gpr<W, kFwRc>(ctx, ip, fwd).u64);
  const uint64_t v1 = s1 + static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm >> 16)});
  R(ctx, ip->rb).u64 = v1;
  VM_NEXT_FWD(v1);
}

enum class LisMemKind { kLwz, kLhz, kLbz, kLd, kStw, kStd, kLfs, kLfd, kStfs, kStfd };

/**
 * lis rA, hi ; mem rD, lo(rA) in one 16-byte record:
 * rd=rD/fD, ra=rA, rb|rc=hi16, imm=precomputed 32-bit EA ((hi<<16) + simm16(lo)).
 */
template <LisMemKind K>
VM_HANDLER(LisMem) {
  const uint64_t hi = static_cast<uint64_t>(int64_t{static_cast<int32_t>(uint32_t{PackedU16(ip)} << 16)});
  R(ctx, ip->ra).u64 = hi;
  const uint32_t ea = ip->imm;
  if constexpr (K == LisMemKind::kLwz) {
    const uint64_t v = Load<uint32_t>(base, ea);
    R(ctx, ip->rd).u64 = v;
    VM_NEXT_FWD(v);
  } else if constexpr (K == LisMemKind::kLhz) {
    const uint64_t v = Load<uint16_t>(base, ea);
    R(ctx, ip->rd).u64 = v;
    VM_NEXT_FWD(v);
  } else if constexpr (K == LisMemKind::kLbz) {
    const uint64_t v = Load<uint8_t>(base, ea);
    R(ctx, ip->rd).u64 = v;
    VM_NEXT_FWD(v);
  } else if constexpr (K == LisMemKind::kLd) {
    const uint64_t v = Load<uint64_t>(base, ea);
    R(ctx, ip->rd).u64 = v;
    VM_NEXT_FWD(v);
  } else if constexpr (K == LisMemKind::kStw) {
    Store<uint32_t>(base, ea, R(ctx, ip->rd).u32);
    VM_NEXT_FWD(hi);
  } else if constexpr (K == LisMemKind::kStd) {
    Store<uint64_t>(base, ea, R(ctx, ip->rd).u64);
    VM_NEXT_FWD(hi);
  } else if constexpr (K == LisMemKind::kLfs) {
    ctx->fpscr.DisableFlushMode();
    const double d = static_cast<double>(std::bit_cast<float>(Load<uint32_t>(base, ea)));
    F(ctx, ip->rd).f64 = d;
    VM_NEXT_FFWD(d);
  } else if constexpr (K == LisMemKind::kLfd) {
    ctx->fpscr.DisableFlushMode();
    PPCRegister f;
    f.u64 = Load<uint64_t>(base, ea);
    F(ctx, ip->rd) = f;
    VM_NEXT_FFWD(f.f64);
  } else if constexpr (K == LisMemKind::kStfs) {
    ctx->fpscr.DisableFlushMode();
    Store<uint32_t>(base, ea, std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rd).f64)));
    VM_NEXT_FWD(hi);
  } else if constexpr (K == LisMemKind::kStfd) {
    ctx->fpscr.DisableFlushMode();
    Store<uint64_t>(base, ea, F(ctx, ip->rd).u64);
    VM_NEXT_FWD(hi);
  }
}

/**
 * lbz/lhz/lwz rD, disp(rA) ; cmp(l)w crF, rD, rB (or rB, rD when Swap) ; bc crF, target (wide 2-rec):
 * ip:   rd=rD, ra=rA, rb=rB, rc=crF|(bit<<3)|(sense<<5), imm=disp
 * ip+1: imm=rel_target
 */
template <typename T, bool SignedCmp, bool Swap, unsigned W, bool Plain = true>
VM_HANDLER(LoadCmpRegBranch) {
  const uint32_t ea = Gpr<W, kFwRa>(ctx, ip, fwd).u32 + ip->imm;
  uint64_t v;
  if constexpr (Plain) {
    if (!IsNoMmio(ea)) [[unlikely]]
      [[clang::musttail]] return LoadCmpRegBranch<T, SignedCmp, Swap, W, false>(ctx, base, ip, fwd,
                                                                                th, ffwd);
    T raw;
    std::memcpy(&raw, Host(base, ea), sizeof(T));
    if constexpr (sizeof(T) > 1)
      raw = std::byteswap(raw);
    v = raw;
  } else {
    v = Load<T>(base, ea);
  }
  R(ctx, ip->rd).u64 = v;
  const PPCRegister other = (ip->rb == ip->rd) ? PPCRegister{.u64 = v} : R(ctx, ip->rb);
  bool lt, gt, eq;
  if constexpr (SignedCmp) {
    const int32_t a = Swap ? other.s32 : static_cast<int32_t>(v);
    const int32_t b = Swap ? static_cast<int32_t>(v) : other.s32;
    lt = a < b;
    gt = a > b;
    eq = a == b;
  } else {
    const uint32_t a = Swap ? other.u32 : static_cast<uint32_t>(v);
    const uint32_t b = Swap ? static_cast<uint32_t>(v) : other.u32;
    lt = a < b;
    gt = a > b;
    eq = a == b;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  const uint8_t meta = ip->rc;
  std::memcpy(&CR(ctx, meta & 7u), &field, sizeof(field));
  fwd = v;
  const unsigned shift = ((meta >> 3) & 3u) * 8u;
  if ((((field >> shift) & 1u) != 0) == (((meta >> 5) & 1u) != 0)) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/**
 * addi rD, rA, simm ; cmp(l)w crF, rD, rB (or rB, rD when Swap) ; bc crF, target (wide 2-rec):
 * ip:   rd=rD, ra=rA, rb=rB, rc=crF|(bit<<3)|(sense<<5), imm=simm32
 * ip+1: imm=rel_target
 */
template <bool SignedCmp, bool Swap, unsigned W>
VM_HANDLER(AddiCmpRegBranch) {
  const uint64_t v = Gpr<W, kFwRa>(ctx, ip, fwd).u64 + Simm64(ip);
  R(ctx, ip->rd).u64 = v;
  const PPCRegister other = (ip->rb == ip->rd) ? PPCRegister{.u64 = v} : Gpr<W, kFwRb>(ctx, ip, fwd);
  bool lt, gt, eq;
  if constexpr (SignedCmp) {
    const int32_t a = Swap ? other.s32 : static_cast<int32_t>(v);
    const int32_t b = Swap ? static_cast<int32_t>(v) : other.s32;
    lt = a < b;
    gt = a > b;
    eq = a == b;
  } else {
    const uint32_t a = Swap ? other.u32 : static_cast<uint32_t>(v);
    const uint32_t b = Swap ? static_cast<uint32_t>(v) : other.u32;
    lt = a < b;
    gt = a > b;
    eq = a == b;
  }
  const uint32_t field =
      uint32_t{lt} | uint32_t{gt} << 8 | uint32_t{eq} << 16 | uint32_t{ctx->xer.so} << 24;
  const uint8_t meta = ip->rc;
  std::memcpy(&CR(ctx, meta & 7u), &field, sizeof(field));
  fwd = v;
  const unsigned shift = ((meta >> 3) & 3u) * 8u;
  if ((((field >> shift) & 1u) != 0) == (((meta >> 5) & 1u) != 0)) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/**
 * lfs fD, disp(rA) ; fcmpu/fcmpo crF, fD, fB (or fB, fD when Swap) ; bc crF, target (wide 2-rec):
 * ip:   rd=fD, ra=rA, rb=fB, rc=crF|(bit<<3)|(sense<<5), imm=disp
 * ip+1: imm=rel_target
 */
template <bool Swap, unsigned W>
VM_HANDLER(LfsFcmpBranch) {
  ctx->fpscr.DisableFlushMode();
  const uint32_t ea = Gpr<W, kFwRa>(ctx, ip, fwd).u32 + ip->imm;
  const double loaded = static_cast<double>(std::bit_cast<float>(Load<uint32_t>(base, ea)));
  F(ctx, ip->rd).f64 = loaded;
  const double other = (ip->rb == ip->rd) ? loaded : F(ctx, ip->rb).f64;
  const uint8_t meta = ip->rc;
  const FpCmpBits c =
      DoFpCompare(ctx, meta & 7u, Swap ? other : loaded, Swap ? loaded : other);
  ffwd = loaded;
  const unsigned shift = ((meta >> 3) & 3u) * 8u;
  if ((((c.field >> shift) & 1u) != 0) == (((meta >> 5) & 1u) != 0)) {
    const VmInsn* t = Rel(ip + 1);
    VM_BRANCH(t);
  }
  [[clang::musttail]] return (ip + 2)->fn(ctx, base, ip + 2, fwd, th, ffwd);
}

/** lwz rD, d(rA) ; rlwinm rT, rD, sh, mb, me (no wrap): rd=rD, ra=rA, rb=rT, rc=sh, imm=d|mb<<16|me<<21. */
template <unsigned W>
VM_HANDLER(LwzRlw) {
  const uint32_t imm = ip->imm;
  const uint32_t ea =
      Gpr<W, kFwRa>(ctx, ip, fwd).u32 + static_cast<uint32_t>(int32_t{static_cast<int16_t>(imm)});
  const uint64_t v = Load<uint32_t>(base, ea);
  R(ctx, ip->rd).u64 = v;
  const uint32_t mb = (imm >> 16) & 31, me = (imm >> 21) & 31;
  const uint64_t mask = (0xFFFFFFFFu >> mb) & (0xFFFFFFFFu << (31 - me));
  const uint64_t r =
      __builtin_rotateleft64(static_cast<uint32_t>(v) | (v << 32), ip->rc) & mask;
  R(ctx, ip->rb).u64 = r;
  VM_NEXT_FWD(r);
}

/** lwz rD, d(rA) ; mr rM, rS: rd=rD, ra=rA, rb=rM, rc=rS, imm=d. */
template <unsigned W>
VM_HANDLER(LwzMr) {
  const uint32_t ea = Gpr<W, kFwRa>(ctx, ip, fwd).u32 + ip->imm;
  const uint64_t v = Load<uint32_t>(base, ea);
  R(ctx, ip->rd).u64 = v;
  const uint64_t mv = (ip->rc == ip->rd) ? v : Gpr<W, kFwRc>(ctx, ip, fwd).u64;
  R(ctx, ip->rb).u64 = mv;
  VM_NEXT_FWD(mv);
}

/** lwz rD, d(rA) ; li rD2, simm16: rd=rD, ra=rA, rb=rD2, imm=d|(simm16<<16). */
template <unsigned W>
VM_HANDLER(LwzLi) {
  const uint32_t imm = ip->imm;
  const uint32_t ea =
      Gpr<W, kFwRa>(ctx, ip, fwd).u32 + static_cast<uint32_t>(int32_t{static_cast<int16_t>(imm)});
  const uint64_t v = Load<uint32_t>(base, ea);
  R(ctx, ip->rd).u64 = v;
  const uint64_t v2 = static_cast<uint64_t>(int64_t{static_cast<int16_t>(imm >> 16)});
  R(ctx, ip->rb).u64 = v2;
  VM_NEXT_FWD(v2);
}

/** lwz rD, d(rA) ; addi rD2, rD, simm16: rd=rD, ra=rA, rb=rD2, imm=d|(simm16<<16). */
template <unsigned W>
VM_HANDLER(LwzAddi) {
  const uint32_t imm = ip->imm;
  const uint32_t ea =
      Gpr<W, kFwRa>(ctx, ip, fwd).u32 + static_cast<uint32_t>(int32_t{static_cast<int16_t>(imm)});
  const uint64_t v = Load<uint32_t>(base, ea);
  R(ctx, ip->rd).u64 = v;
  const uint64_t v2 = v + static_cast<uint64_t>(int64_t{static_cast<int16_t>(imm >> 16)});
  R(ctx, ip->rb).u64 = v2;
  VM_NEXT_FWD(v2);
}

/** addi rT, rA, simm16 ; lwz/stw rD, d(rT): rd=rD, ra=rA, rb=rT, imm=simm16|(d<<16). */
template <bool IsStore, unsigned W>
VM_HANDLER(AddiMem) {
  const uint32_t imm = ip->imm;
  const uint64_t t =
      Gpr<W, kFwRa>(ctx, ip, fwd).u64 + static_cast<uint64_t>(int64_t{static_cast<int16_t>(imm)});
  R(ctx, ip->rb).u64 = t;
  const uint32_t ea =
      static_cast<uint32_t>(t) + static_cast<uint32_t>(int32_t{static_cast<int16_t>(imm >> 16)});
  if constexpr (IsStore) {
    const uint32_t sv =
        (ip->rd == ip->rb) ? static_cast<uint32_t>(t) : Gpr<W, kFwRd>(ctx, ip, fwd).u32;
    Store<uint32_t>(base, ea, sv);
    VM_NEXT_FWD(t);
  } else {
    const uint64_t v = Load<uint32_t>(base, ea);
    R(ctx, ip->rd).u64 = v;
    VM_NEXT_FWD(v);
  }
}

/** li rD, simm16 ; stw rD, d(rA): rd=rD, ra=rA, imm=simm16|(d<<16). */
template <unsigned W>
VM_HANDLER(LiStw) {
  const uint32_t imm = ip->imm;
  const uint64_t v = static_cast<uint64_t>(int64_t{static_cast<int16_t>(imm)});
  R(ctx, ip->rd).u64 = v;
  const uint32_t a =
      (ip->ra == ip->rd) ? static_cast<uint32_t>(v) : Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(imm >> 16)});
  Store<uint32_t>(base, ea, static_cast<uint32_t>(v));
  VM_NEXT_FWD(v);
}

/** li/mr/addi followed by unconditional blr: saves one return dispatch & one record. */
VM_HANDLER(LiBlr) {
  R(ctx, ip->rd).u64 = Simm64(ip);
  VM_RETURN();
}

template <unsigned W>
VM_HANDLER(MrBlr) {
  R(ctx, ip->rd).u64 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  VM_RETURN();
}

template <unsigned W>
VM_HANDLER(AddiBlr) {
  R(ctx, ip->rd).u64 = Gpr<W, kFwRa>(ctx, ip, fwd).u64 + Simm64(ip);
  VM_RETURN();
}

/** li/mr/addi followed by unconditional relative b target: imm=rel_target. */
VM_HANDLER(LiJump) {
  R(ctx, ip->rd).u64 = static_cast<uint64_t>(int64_t{Packed16(ip)});
  const VmInsn* t = Rel(ip);
  VM_BRANCH(t);
}

template <unsigned W>
VM_HANDLER(MrJump) {
  R(ctx, ip->rd).u64 = Gpr<W, kFwRa>(ctx, ip, fwd).u64;
  const VmInsn* t = Rel(ip);
  VM_BRANCH(t);
}

template <unsigned W>
VM_HANDLER(AddiJump) {
  R(ctx, ip->rd).u64 =
      Gpr<W, kFwRa>(ctx, ip, fwd).u64 + static_cast<uint64_t>(int64_t{Packed16(ip)});
  const VmInsn* t = Rel(ip);
  VM_BRANCH(t);
}

/**
 * Simple integer operations a UopPair runs back to back. Each one packs into 32 bits: d, a, b GPR
 * slots in bits 0-14, a 16 bit field in bits 15-30 (simm16, displacement, or rlwinm
 * sh|mb<<5|me<<10) and, for kAddi/kLi, bit 31 set for the addis/lis forms. Semantics match AluX,
 * Rlw, Addi, Li, Srawi and LoadInt for the same instruction.
 */
enum class Uop : uint8_t {
  kAdd,   // add rD,rA,rB
  kSubf,  // subf rD,rA,rB (rB - rA)
  kAnd,   // and/or/xor: d=rA, a=rS
  kOr,
  kXor,
  kRlw,    // rlwinm without wrap or Rc
  kAddi,   // addi/addis with rA != 0
  kLi,     // li/lis
  kSrawi,  // the 16 bit field holds the shift
  kExtsh,
  kExtsb,
  kLwz,  // D-form loads with rA != 0
  kLhz,
  kLbz,
  kCount
};

template <Uop K>
constexpr bool kUopLoad = K == Uop::kLwz || K == Uop::kLhz || K == Uop::kLbz;

/** Effective address of a Uop load. */
VM_INLINE uint32_t UopEa(PPCContext* ctx, uint32_t f) {
  return R(ctx, (f >> 5) & 31).u32 + static_cast<uint32_t>(int32_t{static_cast<int16_t>(f >> 15)});
}

/** Runs one Uop. Checked: a load's address is known to be outside MMIO, so it reads RAM. */
template <Uop K, bool Checked>
VM_INLINE uint64_t UopRun(PPCContext* ctx, uint8_t* base, uint32_t f) {
  const unsigned d = f & 31, a = (f >> 5) & 31, b = (f >> 10) & 31;
  const uint32_t aux = (f >> 15) & 0xFFFF;
  const PPCRegister s = R(ctx, a);
  uint64_t v = 0;
  if constexpr (K == Uop::kAdd)
    v = s.u64 + R(ctx, b).u64;
  if constexpr (K == Uop::kSubf)
    v = R(ctx, b).u64 - s.u64;
  if constexpr (K == Uop::kAnd)
    v = s.u64 & R(ctx, b).u64;
  if constexpr (K == Uop::kOr)
    v = s.u64 | R(ctx, b).u64;
  if constexpr (K == Uop::kXor)
    v = s.u64 ^ R(ctx, b).u64;
  if constexpr (K == Uop::kRlw) {
    const uint32_t sh = aux & 31, mb = (aux >> 5) & 31, me = aux >> 10;
    const uint64_t mask = (0xFFFFFFFFu >> mb) & (0xFFFFFFFFu << (31 - me));
    v = __builtin_rotateleft64(s.u32 | (s.u64 << 32), sh) & mask;
  }
  if constexpr (K == Uop::kAddi || K == Uop::kLi) {
    // aux << 16 is the addis/lis value; shifting it back down sign extends the addi/li one.
    const int32_t imm = static_cast<int32_t>(aux << 16) >> ((f >> 31) ? 0 : 16);
    v = (K == Uop::kAddi ? s.u64 : 0) + static_cast<uint64_t>(int64_t{imm});
  }
  if constexpr (K == Uop::kSrawi) {
    const uint32_t sh = aux & 31;
    ctx->xer.ca = (s.s32 < 0) & ((s.u32 & ((1u << sh) - 1)) != 0);
    v = static_cast<uint64_t>(int64_t{s.s32 >> sh});
  }
  if constexpr (K == Uop::kExtsh)
    v = static_cast<uint64_t>(int64_t{s.s16});
  if constexpr (K == Uop::kExtsb)
    v = static_cast<uint64_t>(int64_t{s.s8});
  if constexpr (K == Uop::kLwz || K == Uop::kLhz || K == Uop::kLbz) {
    using T = std::conditional_t<K == Uop::kLwz, uint32_t,
                                 std::conditional_t<K == Uop::kLhz, uint16_t, uint8_t>>;
    const uint32_t ea = UopEa(ctx, f);
    if constexpr (Checked) {
      T raw;
      std::memcpy(&raw, Host(base, ea), sizeof(T));
      if constexpr (sizeof(T) > 1)
        raw = std::byteswap(raw);
      v = raw;
    } else {
      v = Load<T>(base, ea);
    }
  }
  R(ctx, d).u64 = v;
  return v;
}

/**
 * A UopPair whose load reaches MMIO: runs the pair from op First on with the MMIO aware loads. Out
 * of line, so the fast path makes no call and needs no stack frame.
 */
template <Uop K0, Uop K1, unsigned First>
[[gnu::noinline]] VM_HANDLER(UopPairSlow) {
  uint64_t p;
  std::memcpy(&p, &ip->rd, sizeof(p));
  if constexpr (First == 0)
    UopRun<K0, false>(ctx, base, static_cast<uint32_t>(p));
  const uint64_t v = UopRun<K1, false>(ctx, base, static_cast<uint32_t>(p >> 32));
  VM_NEXT_FWD(v);
}

/** Two adjacent simple ops in one record: rd..rc hold the first's 32 bits, imm the second's. */
template <Uop K0, Uop K1>
VM_HANDLER(UopPair) {
  uint64_t p;
  std::memcpy(&p, &ip->rd, sizeof(p));
  const uint32_t f0 = static_cast<uint32_t>(p), f1 = static_cast<uint32_t>(p >> 32);
  if constexpr (kUopLoad<K0>) {
    if (!IsNoMmio(UopEa(ctx, f0))) [[unlikely]]
      [[clang::musttail]] return UopPairSlow<K0, K1, 0>(ctx, base, ip, fwd, th, ffwd);
  }
  UopRun<K0, true>(ctx, base, f0);
  if constexpr (kUopLoad<K1>) {
    if (!IsNoMmio(UopEa(ctx, f1))) [[unlikely]]
      [[clang::musttail]] return UopPairSlow<K0, K1, 1>(ctx, base, ip, fwd, th, ffwd);
  }
  const uint64_t v = UopRun<K1, true>(ctx, base, f1);
  VM_NEXT_FWD(v);
}

/**
 * A delay loop of no-ops closed by bdnz to its own head (or rX,rX,rX priority hints, nop): only
 * CTR changes. bdnz tests the low 32 bits, so the loop runs low32(ctr) times, or 2^32 times from
 * 0, and leaves ctr minus that count.
 */
VM_HANDLER(CtrDrainLoop) {
  const uint64_t c = ctx->ctr.u64;
  ctx->ctr.u64 = c - (static_cast<uint32_t>(c) ? uint64_t{static_cast<uint32_t>(c)} : 1ull << 32);
  VM_NEXT();
}

// ---------------------------------------------------------------------------------------------
// Decoder

/** Lowered::fwd_out values besides a GPR slot. */
constexpr int kFwdUnknown = -1; /**< fwd holds no known register after this record. */
constexpr int kFwdKeep = -2;    /**< The handler writes no GPR and passes fwd on unchanged. */

struct Lowered {
  VmInsn insn{};
  bool has_target = false; /**< imm is filled with the relative offset to target. */
  bool jump = false;       /**< An unconditional jump: becomes an ExitStub if target leaves. */
  uint32_t target = 0;
  int fwd_out = kFwdUnknown;  /**< GPR slot fwd holds on the fallthrough, or a kFwd value. */
  int ffwd_out = kFwdUnknown; /**< FPR ffwd holds after an FP load or arithmetic record. */
};

/** The GPR slot fwd holds after a record that leaves out, when it held fwd before. */
constexpr int FwdAfter(int fwd, int out) {
  return out == kFwdKeep ? fwd : out;
}

/**
 * The FPR ffwd holds after the record lowered from w, when it held ffwd before. FP loads and FP
 * arithmetic say so themselves; calls, returns, traps and system calls may run code that writes
 * FPRs; nothing else writes one.
 */
int FfwdAfter(int ffwd, uint32_t w, const Lowered& l);

uint32_t FieldSlot(const VmInsn& in, unsigned field) {
  return field == kFwRd ? in.rd : field == kFwRa ? in.ra : field == kFwRb ? in.rb : in.rc;
}

/**
 * The handler variant for insn, given that fwd holds GPR slot fwd: make(W) returns the family
 * member that reads field W from fwd. Fields lists, in order of preference, the fields the family
 * can take from fwd; kFwNone when none of them names that slot.
 */
template <unsigned... Fields, typename F>
HandlerFn PickFwd(int fwd, const VmInsn& in, F make) {
  HandlerFn r = nullptr;
  if (fwd >= 0)
    ((r == nullptr && FieldSlot(in, Fields) == static_cast<uint32_t>(fwd)
          ? (r = make(std::integral_constant<unsigned, Fields>{}))
          : nullptr),
     ...);
  return r ? r : make(std::integral_constant<unsigned, kFwNone>{});
}

constexpr uint32_t Op(uint32_t w) {
  return w >> 26;
}
constexpr uint32_t RD(uint32_t w) {
  return (w >> 21) & 0x1F;
}
constexpr uint32_t RA(uint32_t w) {
  return (w >> 16) & 0x1F;
}
constexpr uint32_t RB(uint32_t w) {
  return (w >> 11) & 0x1F;
}
constexpr uint32_t RC(uint32_t w) {
  return (w >> 6) & 0x1F;
}
constexpr int32_t Simm16(uint32_t w) {
  return static_cast<int16_t>(w & 0xFFFF);
}
constexpr uint32_t Uimm16(uint32_t w) {
  return w & 0xFFFF;
}
constexpr uint32_t Xo10(uint32_t w) {
  return (w >> 1) & 0x3FF;
}
constexpr bool RcBit(uint32_t w) {
  return w & 1;
}
// VMX128 split register fields.
constexpr uint32_t VD128(uint32_t w) {
  return RD(w) | ((w >> 2) & 3) << 5;
}
constexpr uint32_t VA128(uint32_t w) {
  return RA(w) | ((w >> 5) & 1) << 5 | ((w >> 10) & 1) << 6;
}
constexpr uint32_t VB128(uint32_t w) {
  return RB(w) | (w & 3) << 5;
}

uint64_t MaskBits32(uint32_t mb, uint32_t me) {
  // Mask of bits mb..me in 32 bit numbering, wrapping when mb > me.
  const uint32_t from = 0xFFFFFFFFu >> mb, to = 0xFFFFFFFFu << (31 - me);
  return mb <= me ? (from & to) : (from | to);
}

VmInsn Make(HandlerFn fn, uint32_t rd = 0, uint32_t ra = 0, uint32_t rb = 0, uint32_t rc = 0,
            uint32_t imm = 0) {
  return VmInsn{fn,
                static_cast<uint8_t>(rd),
                static_cast<uint8_t>(ra),
                static_cast<uint8_t>(rb),
                static_cast<uint8_t>(rc),
                imm};
}

VmInsn MakePacked(HandlerFn fn, uint32_t rd, uint32_t ra, uint32_t imm16, uint32_t imm) {
  return Make(fn, rd, ra, imm16 & 0xFF, (imm16 >> 8) & 0xFF, imm);
}

template <unsigned W, size_t... I>
constexpr std::array<HandlerFn, sizeof...(I)> PairTable(std::index_sequence<I...>) {
  return {&AluPair<kPairOps[I / 5], kPairOps[I % 5], W>...};
}

template <unsigned W>
HandlerFn AluPairFor(int k0, int k1) {
  static constexpr auto kTable = PairTable<W>(std::make_index_sequence<25>{});
  return kTable[k0 * 5 + k1];
}

template <bool Rc, unsigned W>
HandlerFn AluFor(uint32_t xo) {
  switch (xo) {
    case 266:
      return &AluX<Alu::kAdd, Rc, W>;
    case 40:
      return &AluX<Alu::kSubf, Rc, W>;
    case 104:
      return &AluX<Alu::kNeg, Rc, W>;
    case 235:
      return &AluX<Alu::kMullw, Rc, W>;
    case 75:
      return &AluX<Alu::kMulhw, Rc, W>;
    case 11:
      return &AluX<Alu::kMulhwu, Rc, W>;
    case 491:
      return &AluX<Alu::kDivw, Rc, W>;
    case 459:
      return &AluX<Alu::kDivwu, Rc, W>;
    case 10:
      return &AluX<Alu::kAddc, Rc, W>;
    case 138:
      return &AluX<Alu::kAdde, Rc, W>;
    case 202:
      return &AluX<Alu::kAddze, Rc, W>;
    case 234:
      return &AluX<Alu::kAddme, Rc, W>;
    case 8:
      return &AluX<Alu::kSubfc, Rc, W>;
    case 136:
      return &AluX<Alu::kSubfe, Rc, W>;
    case 200:
      return &AluX<Alu::kSubfze, Rc, W>;
    case 232:
      return &AluX<Alu::kSubfme, Rc, W>;
    case 233:
      return &AluX<Alu::kMulld, Rc, W>;
    case 73:
      return &AluX<Alu::kMulhd, Rc, W>;
    case 9:
      return &AluX<Alu::kMulhdu, Rc, W>;
    case 489:
      return &AluX<Alu::kDivd, Rc, W>;
    case 457:
      return &AluX<Alu::kDivdu, Rc, W>;
    default:
      return nullptr;
  }
}

template <bool Rc, unsigned W>
HandlerFn LogicFor(uint32_t xo) {
  switch (xo) {
    case 28:
      return &AluX<Alu::kAnd, Rc, W>;
    case 60:
      return &AluX<Alu::kAndc, Rc, W>;
    case 444:
      return &AluX<Alu::kOr, Rc, W>;
    case 124:
      return &AluX<Alu::kNor, Rc, W>;
    case 316:
      return &AluX<Alu::kXor, Rc, W>;
    case 24:
      return &AluX<Alu::kSlw, Rc, W>;
    case 536:
      return &AluX<Alu::kSrw, Rc, W>;
    case 792:
      return &AluX<Alu::kSraw, Rc, W>;
    case 922:
      return &AluX<Alu::kExtsh, Rc, W>;
    case 954:
      return &AluX<Alu::kExtsb, Rc, W>;
    case 986:
      return &AluX<Alu::kExtsw, Rc, W>;
    case 26:
      return &AluX<Alu::kCntlzw, Rc, W>;
    case 476:
      return &AluX<Alu::kNand, Rc, W>;
    case 284:
      return &AluX<Alu::kEqv, Rc, W>;
    case 412:
      return &AluX<Alu::kOrc, Rc, W>;
    case 27:
      return &AluX<Alu::kSld, Rc, W>;
    case 539:
      return &AluX<Alu::kSrd, Rc, W>;
    case 794:
      return &AluX<Alu::kSrad, Rc, W>;
    case 58:
      return &AluX<Alu::kCntlzd, Rc, W>;
    default:
      return nullptr;
  }
}

constexpr bool IsUpdate(Ea m) {
  return m == Ea::kDUpdate || m == Ea::kXUpdate;
}
constexpr bool IsXForm(Ea m) {
  return m == Ea::kX || m == Ea::kXUpdate;
}

// The memory handler for ra (0 means the literal 0) whose operand field w, if any, comes from fwd.
template <typename T, bool Signed, Ea Mode>
HandlerFn LoadFor(uint32_t ra, unsigned w) {
  if constexpr (!IsUpdate(Mode)) {
    if (!ra) {
      if constexpr (IsXForm(Mode))
        if (w == kFwRb)
          return &LoadInt<T, Signed, Mode, true, kFwRb>;
      return &LoadInt<T, Signed, Mode, true, kFwNone>;
    }
  }
  if (w == kFwRa)
    return &LoadInt<T, Signed, Mode, false, kFwRa>;
  if constexpr (IsXForm(Mode))
    if (w == kFwRb)
      return &LoadInt<T, Signed, Mode, false, kFwRb>;
  return &LoadInt<T, Signed, Mode, false, kFwNone>;
}
template <typename T, Ea Mode>
HandlerFn StoreFor(uint32_t ra, unsigned w) {
  if constexpr (!IsUpdate(Mode)) {
    if (!ra) {
      if (w == kFwRd)
        return &StoreInt<T, Mode, true, kFwRd>;
      if constexpr (IsXForm(Mode))
        if (w == kFwRb)
          return &StoreInt<T, Mode, true, kFwRb>;
      return &StoreInt<T, Mode, true, kFwNone>;
    }
  }
  if (w == kFwRd)
    return &StoreInt<T, Mode, false, kFwRd>;
  if (w == kFwRa)
    return &StoreInt<T, Mode, false, kFwRa>;
  if constexpr (IsXForm(Mode))
    if (w == kFwRb)
      return &StoreInt<T, Mode, false, kFwRb>;
  return &StoreInt<T, Mode, false, kFwNone>;
}
template <bool Single, bool IsStore, Ea Mode, bool FV>
HandlerFn FpMemFor(uint32_t ra, unsigned w) {
  if constexpr (!IsUpdate(Mode)) {
    if (!ra) {
      if constexpr (IsXForm(Mode))
        if (w == kFwRb)
          return &FpMem<Single, IsStore, Mode, true, kFwRb, FV>;
      return &FpMem<Single, IsStore, Mode, true, kFwNone, FV>;
    }
  }
  if (w == kFwRa)
    return &FpMem<Single, IsStore, Mode, false, kFwRa, FV>;
  if constexpr (IsXForm(Mode))
    if (w == kFwRb)
      return &FpMem<Single, IsStore, Mode, false, kFwRb, FV>;
  return &FpMem<Single, IsStore, Mode, false, kFwNone, FV>;
}
/** FpMemFor, with the stored FPR taken from ffwd when fv is set (stores only). */
template <bool Single, bool IsStore, Ea Mode>
HandlerFn FpMemFor(uint32_t ra, unsigned w, bool fv) {
  if constexpr (IsStore)
    if (fv)
      return FpMemFor<Single, IsStore, Mode, true>(ra, w);
  return FpMemFor<Single, IsStore, Mode, false>(ra, w);
}

/** The FpArith member for op (single only where a single precision form exists) and W. */
template <unsigned W>
HandlerFn FpFor(Fp op, bool single) {
#define VM_FP_BOTH(k) \
  case Fp::k:         \
    return single ? &FpArith<Fp::k, true, W> : &FpArith<Fp::k, false, W>;
#define VM_FP_DOUBLE(k) \
  case Fp::k:           \
    return &FpArith<Fp::k, false, W>;
  switch (op) {
    VM_FP_BOTH(kDiv)
    VM_FP_BOTH(kSub)
    VM_FP_BOTH(kAdd)
    VM_FP_BOTH(kMul)
    VM_FP_BOTH(kMsub)
    VM_FP_BOTH(kMadd)
    VM_FP_BOTH(kNmsub)
    VM_FP_BOTH(kNmadd)
    VM_FP_BOTH(kSqrt)
    VM_FP_DOUBLE(kSel)
    VM_FP_DOUBLE(kRes)
    VM_FP_DOUBLE(kRsqrte)
    VM_FP_DOUBLE(kRsp)
    VM_FP_DOUBLE(kCtiw)
    VM_FP_DOUBLE(kCtiwz)
    VM_FP_DOUBLE(kNeg)
    VM_FP_DOUBLE(kMr)
    VM_FP_DOUBLE(kNabs)
    VM_FP_DOUBLE(kAbs)
    VM_FP_DOUBLE(kCtid)
    VM_FP_DOUBLE(kCtidz)
    VM_FP_DOUBLE(kCfid)
  }
#undef VM_FP_BOTH
#undef VM_FP_DOUBLE
  return nullptr;
}

/** Lowers a D-form or X-form memory op. Returns false if it is not one. */
bool LowerMemory(uint32_t w, Lowered& out, int fwd, int ffwd) {
  const uint32_t d = RD(w), a = RA(w), b = RB(w);
  const uint32_t sd = GprSlot(d), sa = GprSlot(a), sb = GprSlot(b);
  const uint32_t disp = static_cast<uint32_t>(Simm16(w));
  HandlerFn fn = nullptr;
  bool fpr = false, update = false;
  // The operand to take from fwd: wl for loads (address only), ws for stores (value first).
  const auto holds = [fwd](uint32_t slot) {
    return fwd >= 0 && slot == static_cast<uint32_t>(fwd);
  };
  const bool xform = Op(w) == 31;
  const unsigned wl = a && holds(sa) ? kFwRa : xform && holds(sb) ? kFwRb : kFwNone;
  const unsigned ws = holds(sd) ? kFwRd : wl;
  const bool fv = ffwd >= 0 && d == static_cast<uint32_t>(ffwd);  // stored FPR is in ffwd
  out.ffwd_out = static_cast<int>(d);  // an FP load forwards frD; the translator applies it
  const uint32_t xo10 = Xo10(w);
  const bool int_load = (Op(w) >= 32 && Op(w) <= 35) || (Op(w) >= 40 && Op(w) <= 43) ||
                        Op(w) == 58 ||
                        (xform && (xo10 == 23 || xo10 == 55 || xo10 == 87 || xo10 == 119 ||
                                   xo10 == 279 || xo10 == 343 || xo10 == 21 || xo10 == 341 ||
                                   xo10 == 311 || xo10 == 375 || xo10 == 53 || xo10 == 373));
  // An integer load forwards rD, unless an update form also wrote rD as rA. Stores and FPR or VR
  // loads leave the GPRs alone unless they update rA.
  const auto fwd_out = [&] {
    if (int_load)
      return update && sd == sa ? kFwdUnknown : static_cast<int>(sd);
    return update && holds(sa) ? kFwdUnknown : kFwdKeep;  // an update writes rA only
  };
  switch (Op(w)) {
    case 32:
      fn = LoadFor<uint32_t, false, Ea::kD>(a, wl);
      break;
    case 33:
      fn = LoadFor<uint32_t, false, Ea::kDUpdate>(a, wl);
      update = true;
      break;
    case 34:
      fn = LoadFor<uint8_t, false, Ea::kD>(a, wl);
      break;
    case 35:
      fn = LoadFor<uint8_t, false, Ea::kDUpdate>(a, wl);
      update = true;
      break;
    case 36:
      fn = StoreFor<uint32_t, Ea::kD>(a, ws);
      break;
    case 37:
      fn = StoreFor<uint32_t, Ea::kDUpdate>(a, ws);
      update = true;
      break;
    case 38:
      fn = StoreFor<uint8_t, Ea::kD>(a, ws);
      break;
    case 39:
      fn = StoreFor<uint8_t, Ea::kDUpdate>(a, ws);
      update = true;
      break;
    case 40:
      fn = LoadFor<uint16_t, false, Ea::kD>(a, wl);
      break;
    case 41:
      fn = LoadFor<uint16_t, false, Ea::kDUpdate>(a, wl);
      update = true;
      break;
    case 42:
      fn = LoadFor<uint16_t, true, Ea::kD>(a, wl);
      break;
    case 43:
      fn = LoadFor<uint16_t, true, Ea::kDUpdate>(a, wl);
      update = true;
      break;
    case 44:
      fn = StoreFor<uint16_t, Ea::kD>(a, ws);
      break;
    case 45:
      fn = StoreFor<uint16_t, Ea::kDUpdate>(a, ws);
      update = true;
      break;
    case 48:
      fn = FpMemFor<true, false, Ea::kD>(a, wl, fv);
      fpr = true;
      break;
    case 49:
      fn = FpMemFor<true, false, Ea::kDUpdate>(a, wl, fv);
      fpr = update = true;
      break;
    case 50:
      fn = FpMemFor<false, false, Ea::kD>(a, wl, fv);
      fpr = true;
      break;
    case 51:
      fn = FpMemFor<false, false, Ea::kDUpdate>(a, wl, fv);
      fpr = update = true;
      break;
    case 52:
      fn = FpMemFor<true, true, Ea::kD>(a, wl, fv);
      fpr = true;
      break;
    case 53:
      fn = FpMemFor<true, true, Ea::kDUpdate>(a, wl, fv);
      fpr = update = true;
      break;
    case 54:
      fn = FpMemFor<false, true, Ea::kD>(a, wl, fv);
      fpr = true;
      break;
    case 55:
      fn = FpMemFor<false, true, Ea::kDUpdate>(a, wl, fv);
      fpr = update = true;
      break;
    case 58:
    case 62: {
      const uint32_t ds = static_cast<uint32_t>(Simm16(w & ~3u));
      const uint32_t kind = w & 3;
      if (Op(w) == 58) {
        if (kind == 0)
          fn = LoadFor<uint64_t, false, Ea::kD>(a, wl);
        if (kind == 1) {
          fn = LoadFor<uint64_t, false, Ea::kDUpdate>(a, wl);
          update = true;
        }
        if (kind == 2)
          fn = LoadFor<uint32_t, true, Ea::kD>(a, wl);
      } else {
        if (kind == 0)
          fn = StoreFor<uint64_t, Ea::kD>(a, ws);
        if (kind == 1) {
          fn = StoreFor<uint64_t, Ea::kDUpdate>(a, ws);
          update = true;
        }
      }
      if (!fn || (update && a == 0))
        return false;
      out.insn = Make(fn, sd, sa, 0, 0, ds);
      out.fwd_out = fwd_out();
      return true;
    }
    case 31: {
      switch (Xo10(w)) {
        case 23:
          fn = LoadFor<uint32_t, false, Ea::kX>(a, wl);
          break;
        case 55:
          fn = LoadFor<uint32_t, false, Ea::kXUpdate>(a, wl);
          update = true;
          break;
        case 87:
          fn = LoadFor<uint8_t, false, Ea::kX>(a, wl);
          break;
        case 119:
          fn = LoadFor<uint8_t, false, Ea::kXUpdate>(a, wl);
          update = true;
          break;
        case 279:
          fn = LoadFor<uint16_t, false, Ea::kX>(a, wl);
          break;
        case 343:
          fn = LoadFor<uint16_t, true, Ea::kX>(a, wl);
          break;
        case 21:
          fn = LoadFor<uint64_t, false, Ea::kX>(a, wl);
          break;
        case 341:
          fn = LoadFor<uint32_t, true, Ea::kX>(a, wl);
          break;
        case 151:
          fn = StoreFor<uint32_t, Ea::kX>(a, ws);
          break;
        case 183:
          fn = StoreFor<uint32_t, Ea::kXUpdate>(a, ws);
          update = true;
          break;
        case 215:
          fn = StoreFor<uint8_t, Ea::kX>(a, ws);
          break;
        case 407:
          fn = StoreFor<uint16_t, Ea::kX>(a, ws);
          break;
        case 149:
          fn = StoreFor<uint64_t, Ea::kX>(a, ws);
          break;
        case 535:
          fn = FpMemFor<true, false, Ea::kX>(a, wl, fv);
          fpr = true;
          break;
        case 599:
          fn = FpMemFor<false, false, Ea::kX>(a, wl, fv);
          fpr = true;
          break;
        case 663:
          fn = FpMemFor<true, true, Ea::kX>(a, wl, fv);
          fpr = true;
          break;
        case 727:
          fn = FpMemFor<false, true, Ea::kX>(a, wl, fv);
          fpr = true;
          break;
        case 311:
          fn = LoadFor<uint16_t, false, Ea::kXUpdate>(a, wl);
          update = true;
          break;
        case 375:
          fn = LoadFor<uint16_t, true, Ea::kXUpdate>(a, wl);
          update = true;
          break;
        case 53:
          fn = LoadFor<uint64_t, false, Ea::kXUpdate>(a, wl);
          update = true;
          break;
        case 373:
          fn = LoadFor<uint32_t, true, Ea::kXUpdate>(a, wl);
          update = true;
          break;
        case 247:
          fn = StoreFor<uint8_t, Ea::kXUpdate>(a, ws);
          update = true;
          break;
        case 439:
          fn = StoreFor<uint16_t, Ea::kXUpdate>(a, ws);
          update = true;
          break;
        case 181:
          fn = StoreFor<uint64_t, Ea::kXUpdate>(a, ws);
          update = true;
          break;
        case 567:
          fn = FpMemFor<true, false, Ea::kXUpdate>(a, wl, fv);
          fpr = update = true;
          break;
        case 631:
          fn = FpMemFor<false, false, Ea::kXUpdate>(a, wl, fv);
          fpr = update = true;
          break;
        case 695:
          fn = FpMemFor<true, true, Ea::kXUpdate>(a, wl, fv);
          fpr = update = true;
          break;
        case 759:
          fn = FpMemFor<false, true, Ea::kXUpdate>(a, wl, fv);
          fpr = update = true;
          break;
        case 103:  // lvx
        case 359:  // lvxl
        case 7:    // lvebx, lvehx and lvewx load the aligned quadword, as in AOT code
        case 39:
        case 71:
          fn = a ? &VecMem<false, false> : &VecMem<false, true>;
          break;
        case 231:  // stvx
        case 487:  // stvxl
          fn = a ? &VecMem<true, false> : &VecMem<true, true>;
          break;
        default:
          return false;
      }
      if (update && a == 0)
        return false;
      const uint32_t xo = Xo10(w);
      const bool vec =
          xo == 103 || xo == 359 || xo == 7 || xo == 39 || xo == 71 || xo == 231 || xo == 487;
      out.insn = Make(fn, vec ? d : fpr ? d : sd, sa, sb, 0, 0);
      out.fwd_out = fwd_out();
      return true;
    }
    case 46:
    case 47:
      if (a == 0)
        return false;
      out.insn = Make(Op(w) == 47 ? &Multiple<true> : &Multiple<false>, d, sa, 0, 0, disp);
      return true;
    default:
      return false;
  }
  if (update && a == 0)
    return false;
  out.insn = Make(fn, fpr ? d : sd, sa, 0, 0, disp);
  out.fwd_out = fwd_out();
  return true;
}

/** lvlx, lvrx, lvsl, lvsr, stvlx, stvrx and the element stores, by their op 31 xo. */
bool LowerVecPartial(uint32_t xo, uint32_t vr, uint32_t sa, uint32_t sb, bool ra0, Lowered& out) {
  auto pick = [ra0](HandlerFn with_ra, HandlerFn ra_zero) { return ra0 ? ra_zero : with_ra; };
  HandlerFn fn = nullptr;
  switch (xo) {
    case 519:
    case 775:
      fn = pick(&VecPartial<VecLs::kLeft, false>, &VecPartial<VecLs::kLeft, true>);
      break;
    case 551:
    case 807:
      fn = pick(&VecPartial<VecLs::kRight, false>, &VecPartial<VecLs::kRight, true>);
      break;
    case 6:
      fn = pick(&VecPartial<VecLs::kShiftL, false>, &VecPartial<VecLs::kShiftL, true>);
      break;
    case 38:
      fn = pick(&VecPartial<VecLs::kShiftR, false>, &VecPartial<VecLs::kShiftR, true>);
      break;
    case 647:
    case 903:
      fn = pick(&VecPartial<VecLs::kStoreLeft, false>, &VecPartial<VecLs::kStoreLeft, true>);
      break;
    case 679:
    case 935:
      fn = pick(&VecPartial<VecLs::kStoreRight, false>, &VecPartial<VecLs::kStoreRight, true>);
      break;
    case 135:
      fn = pick(&VecPartial<VecLs::kStoreB, false>, &VecPartial<VecLs::kStoreB, true>);
      break;
    case 167:
      fn = pick(&VecPartial<VecLs::kStoreH, false>, &VecPartial<VecLs::kStoreH, true>);
      break;
    case 199:
      fn = pick(&VecPartial<VecLs::kStoreW, false>, &VecPartial<VecLs::kStoreW, true>);
      break;
    default:
      return false;
  }
  out.insn = Make(fn, vr, sa, sb);
  return true;
}

template <VOp K>
constexpr HandlerFn kV = &VecOp<K, false>;
template <VOp K>
constexpr HandlerFn kVRc = &VecOp<K, true>;

constexpr uint32_t Simm5(uint32_t v) {
  return static_cast<uint32_t>(static_cast<int32_t>(v << 27) >> 27);
}

/** VMX and VMX128 ops the main decoder does not handle itself. Returns false if not one. */
bool LowerVmx(uint32_t w, Lowered& out) {
  struct Entry {
    uint32_t key;
    HandlerFn fn;
  };
  const auto find = [](const auto& table, uint32_t key) -> HandlerFn {
    for (const Entry& e : table)
      if (e.key == key)
        return e.fn;
    return nullptr;
  };
  if (Op(w) == 4) {
    const uint32_t d = RD(w), a = RA(w), b = RB(w);
    if (w & 0x10) {  // vsldoi128, the only op 4 form with this bit
      out.insn = Make(kV<VOp::kSldoi>, VD128(w), VA128(w), VB128(w), 0, (w >> 6) & 15);
      return true;
    }
    if ((w & 0x3F) == 42) {  // vsel vD,vA,vB,vC
      out.insn = Make(kV<VOp::kSel>, d, a, b, RC(w));
      return true;
    }
    if ((w & 0x3F) == 44) {  // vsldoi vD,vA,vB,SH
      out.insn = Make(kV<VOp::kSldoi>, d, a, b, 0, (w >> 6) & 15);
      return true;
    }
    static constexpr Entry kBinary[] = {
        {0, kV<VOp::kAddUbm>},
        {64, kV<VOp::kAddUhm>},
        {128, kV<VOp::kAddUwm>},
        {768, kV<VOp::kAddSbs>},
        {832, kV<VOp::kAddShs>},
        {896, kV<VOp::kAddSws>},
        {512, kV<VOp::kAddUbs>},
        {576, kV<VOp::kAddUhs>},
        {640, kV<VOp::kAddUws>},
        {1024, kV<VOp::kSubUbm>},
        {1088, kV<VOp::kSubUhm>},
        {1152, kV<VOp::kSubUwm>},
        {1792, kV<VOp::kSubSbs>},
        {1856, kV<VOp::kSubShs>},
        {1920, kV<VOp::kSubSws>},
        {1536, kV<VOp::kSubUbs>},
        {1600, kV<VOp::kSubUhs>},
        {1664, kV<VOp::kSubUws>},
        {258, kV<VOp::kMaxSb>},
        {322, kV<VOp::kMaxSh>},
        {386, kV<VOp::kMaxSw>},
        {2, kV<VOp::kMaxUb>},
        {66, kV<VOp::kMaxUh>},
        {130, kV<VOp::kMaxUw>},
        {770, kV<VOp::kMinSb>},
        {834, kV<VOp::kMinSh>},
        {898, kV<VOp::kMinSw>},
        {514, kV<VOp::kMinUb>},
        {578, kV<VOp::kMinUh>},
        {642, kV<VOp::kMinUw>},
        {1282, kV<VOp::kAvgSb>},
        {1346, kV<VOp::kAvgSh>},
        {1410, kV<VOp::kAvgSw>},
        {1026, kV<VOp::kAvgUb>},
        {1090, kV<VOp::kAvgUh>},
        {1154, kV<VOp::kAvgUw>},
        {12, kV<VOp::kMrghb>},
        {76, kV<VOp::kMrghh>},
        {140, kV<VOp::kMrghw>},
        {268, kV<VOp::kMrglb>},
        {332, kV<VOp::kMrglh>},
        {396, kV<VOp::kMrglw>},
        {260, kV<VOp::kSlb>},
        {324, kV<VOp::kSlh>},
        {388, kV<VOp::kSlw>},
        {516, kV<VOp::kSrb>},
        {580, kV<VOp::kSrh>},
        {644, kV<VOp::kSrw>},
        {772, kV<VOp::kSrab>},
        {836, kV<VOp::kSrah>},
        {900, kV<VOp::kSraw>},
        {68, kV<VOp::kRlh>},
        {132, kV<VOp::kRlw>},
        {452, kV<VOp::kSl>},
        {708, kV<VOp::kSr>},
        {1036, kV<VOp::kSlo>},
        {1100, kV<VOp::kSro>},
        {14, kV<VOp::kPkuhum>},
        {78, kV<VOp::kPkuwum>},
        {142, kV<VOp::kPkuhus>},
        {206, kV<VOp::kPkuwus>},
        {398, kV<VOp::kPkshss>},
        {270, kV<VOp::kPkshus>},
        {462, kV<VOp::kPkswss>},
        {334, kV<VOp::kPkswus>},
        {782, kV<VOp::kPkpx>},
        {1034, kV<VOp::kMaxfp>},
        {1098, kV<VOp::kMinfp>},
        {1284, &VecArith<Vec::kNor>},
        // vB only.
        {266, kV<VOp::kRefp>},
        {330, kV<VOp::kRsqrtefp>},
        {394, kV<VOp::kExptefp>},
        {458, kV<VOp::kLogefp>},
        {714, kV<VOp::kRfim>},
        {522, kV<VOp::kRfin>},
        {650, kV<VOp::kRfip>},
        {586, kV<VOp::kRfiz>},
        {526, kV<VOp::kUpkhsb>},
        {590, kV<VOp::kUpkhsh>},
        {654, kV<VOp::kUpklsb>},
        {718, kV<VOp::kUpklsh>},
        {1604, kV<VOp::kMtvscr>},
        {1540, kV<VOp::kMfvscr>},
    };
    static constexpr Entry kImmediate[] = {
        // vD, vB, UIMM in the vA field
        {842, kV<VOp::kCfsx>},  {778, kV<VOp::kCfux>},  {970, kV<VOp::kCtsxs>},
        {906, kV<VOp::kCtuxs>}, {524, kV<VOp::kSpltb>}, {588, kV<VOp::kSplth>},
    };
    static constexpr Entry kSplatImm[] = {
        {780, kV<VOp::kSplat8>}, {844, kV<VOp::kSplat16>}, {908, kV<VOp::kSplat32>}};
    static constexpr Entry kCompare[] = {
        {6, kV<VOp::kCmpequb>},   {70, kV<VOp::kCmpequh>},  {134, kV<VOp::kCmpequw>},
        {518, kV<VOp::kCmpgtub>}, {582, kV<VOp::kCmpgtuh>}, {646, kV<VOp::kCmpgtuw>},
        {774, kV<VOp::kCmpgtsb>}, {838, kV<VOp::kCmpgtsh>}, {902, kV<VOp::kCmpgtsw>},
        {198, kV<VOp::kCmpeqfp>}, {454, kV<VOp::kCmpgefp>}, {710, kV<VOp::kCmpgtfp>},
        {966, kV<VOp::kCmpbfp>},
    };
    static constexpr Entry kCompareRc[] = {
        {6, kVRc<VOp::kCmpequb>},   {70, kVRc<VOp::kCmpequh>},  {134, kVRc<VOp::kCmpequw>},
        {518, kVRc<VOp::kCmpgtub>}, {582, kVRc<VOp::kCmpgtuh>}, {646, kVRc<VOp::kCmpgtuw>},
        {774, kVRc<VOp::kCmpgtsb>}, {838, kVRc<VOp::kCmpgtsh>}, {902, kVRc<VOp::kCmpgtsw>},
        {198, kVRc<VOp::kCmpeqfp>}, {454, kVRc<VOp::kCmpgefp>}, {710, kVRc<VOp::kCmpgtfp>},
        {966, kVRc<VOp::kCmpbfp>},
    };
    if (HandlerFn fn = find(kBinary, w & 0x7FF)) {
      out.insn = Make(fn, d, a, b);
      return true;
    }
    if (HandlerFn fn = find(kImmediate, w & 0x7FF)) {
      out.insn = Make(fn, d, 0, b, 0, a);
      return true;
    }
    if (HandlerFn fn = find(kSplatImm, w & 0x7FF)) {
      out.insn = Make(fn, d, 0, 0, 0, Simm5(a));
      return true;
    }
    if (HandlerFn fn = find((w & 0x400) ? kCompareRc : kCompare, w & 0x3FF)) {
      out.insn = Make(fn, d, a, b);
      return true;
    }
    return false;
  }

  const uint32_t vd = VD128(w), va = VA128(w), vb = VB128(w), uimm = RA(w);
  if (Op(w) == 5) {
    static constexpr Entry kOp5[] = {
        {0x190, kV<VOp::kDot3>},   {0x200, kV<VOp::kPkshss>}, {0x240, kV<VOp::kPkshus>},
        {0x280, kV<VOp::kPkswss>}, {0x2C0, kV<VOp::kPkswus>}, {0x300, kV<VOp::kPkuhum>},
        {0x340, kV<VOp::kPkuhus>}, {0x380, kV<VOp::kPkuwum>}, {0x3C0, kV<VOp::kPkuwus>},
        {0x390, kV<VOp::kSlo>},    {0x3D0, kV<VOp::kSro>},
    };
    if ((w & 0x3D0) == 0x350) {  // vsel128 vD,vA,vB with vD as the mask
      out.insn = Make(kV<VOp::kSel>, vd, va, vb, vd);
      return true;
    }
    if (HandlerFn fn = find(kOp5, w & 0x3D0)) {
      out.insn = Make(fn, vd, va, vb);
      return true;
    }
    return false;
  }
  if (Op(w) != 6)
    return false;
  static constexpr Entry kUnary128[] = {
      // VX128_3: vD, vB, UIMM
      {0x230, kV<VOp::kCtsxs>},    {0x270, kV<VOp::kCtuxs>},   {0x2B0, kV<VOp::kCfsx>},
      {0x2F0, kV<VOp::kCfux>},     {0x330, kV<VOp::kRfim>},    {0x370, kV<VOp::kRfin>},
      {0x3B0, kV<VOp::kRfip>},     {0x3F0, kV<VOp::kRfiz>},    {0x630, kV<VOp::kRefp>},
      {0x670, kV<VOp::kRsqrtefp>}, {0x6B0, kV<VOp::kExptefp>}, {0x6F0, kV<VOp::kLogefp>},
      {0x730, kV<VOp::kSpltw>},
  };
  if (HandlerFn fn = find(kUnary128, w & 0x7F0)) {
    out.insn = Make(fn, vd, 0, vb, 0, uimm);
    return true;
  }
  if ((w & 0x7F0) == 0x770) {  // vspltisw128
    out.insn = Make(kV<VOp::kSplat32>, vd, 0, 0, 0, Simm5(uimm));
    return true;
  }
  if ((w & 0x7F0) == 0x7F0) {  // vupkd3d128, format 7 is undefined
    if ((uimm >> 2) > 6)
      return false;
    out.insn = Make(kV<VOp::kUpkd3d>, vd, 0, vb, 0, uimm >> 2);
    return true;
  }
  if ((w & 0x730) == 0x610) {  // vpkd3d128 vD, vB, type, mask, shift
    const uint32_t type = (w >> 18) & 7, mask = (w >> 16) & 3, shift = (w >> 6) & 3;
    if (type > 6)
      return false;
    out.insn = Make(kPackD3D[type * 16 + mask * 4 + shift], vd, 0, vb);
    return true;
  }
  if ((w & 0x730) == 0x710) {  // vrlimi128 vD, vB, mask, rotate
    out.insn = Make(kV<VOp::kRlimi>, vd, 0, vb, 0, (uimm & 0xF) | ((w >> 6) & 3) << 4);
    return true;
  }
  if ((w & 0x630) == 0x210) {  // vpermwi128: guest element i takes (perm >> 6 - 2i) & 3
    const uint32_t perm = uimm | ((w >> 6) & 7) << 5;
    uint32_t host = 0;
    for (uint32_t j = 0; j < 4; j++)
      host |= (3 - ((perm >> (2 * j)) & 3)) << (2 * j);
    out.insn = Make(kV<VOp::kPermwi>, vd, 0, vb, 0, host);
    return true;
  }
  static constexpr Entry kBinary128[] = {
      {0x000, kV<VOp::kCmpeqfp>},   {0x040, kVRc<VOp::kCmpeqfp>}, {0x080, kV<VOp::kCmpgefp>},
      {0x0C0, kVRc<VOp::kCmpgefp>}, {0x100, kV<VOp::kCmpgtfp>},   {0x140, kVRc<VOp::kCmpgtfp>},
      {0x180, kV<VOp::kCmpbfp>},    {0x1C0, kVRc<VOp::kCmpbfp>},  {0x200, kV<VOp::kCmpequw>},
      {0x240, kVRc<VOp::kCmpequw>}, {0x050, kV<VOp::kRlw>},       {0x0D0, kV<VOp::kSlw>},
      {0x150, kV<VOp::kSraw>},      {0x1D0, kV<VOp::kSrw>},       {0x280, kV<VOp::kMaxfp>},
      {0x2C0, kV<VOp::kMinfp>},     {0x300, kV<VOp::kMrghw>},     {0x340, kV<VOp::kMrglw>},
  };
  if (HandlerFn fn = find(kBinary128, w & 0x3D0)) {
    out.insn = Make(fn, vd, va, vb);
    return true;
  }
  if ((w & 0x3D0) == 0x380 || (w & 0x3D0) == 0x3C0) {  // vupk[hl]sb128, or the sh forms
    const bool high = (w & 0x3D0) == 0x380, half = va == 0x60;
    const HandlerFn fn = high ? (half ? kV<VOp::kUpkhsh> : kV<VOp::kUpkhsb>)
                              : (half ? kV<VOp::kUpklsh> : kV<VOp::kUpklsb>);
    out.insn = Make(fn, vd, 0, vb);
    return true;
  }
  return false;
}

/** Lowers one instruction. Returns false if unsupported. */
bool LowerOne(uint32_t w, uint32_t pc, Lowered& out, std::vector<Lowered>& extra,
              const std::function<int(uint32_t)>& host_index, int fwd, int ffwd) {
  const uint32_t d = RD(w), a = RA(w), b = RB(w);
  const uint32_t sd = GprSlot(d), sa = GprSlot(a), sb = GprSlot(b);
  if (LowerMemory(w, out, fwd, ffwd))
    return true;
  // LowerMemory claims frD for FP loads up front; mtfsf and mffs must not inherit that claim.
  out.ffwd_out = kFwdUnknown;
  // VMX and VMX128 handlers read and write VRs, VSCR and CR6 only.
  if (Op(w) == 4 || Op(w) == 5 || Op(w) == 6)
    out.fwd_out = kFwdKeep;
  switch (Op(w)) {
    case 2:  // tdi
    case 3:  // twi
      if (Op(w) == 3 && d == 0x1F && a == 0)
        out.insn = Make(&TrapAlways, 0, 0, 0, 0, Uimm16(w));
      else if (d == 0)
        out.insn = Make(&Nop);
      else
        out.insn = Make(Op(w) == 2 ? &TrapIf<true> : &TrapIf<false>, d, sa, 0, 1,
                        static_cast<uint32_t>(Simm16(w)));
      return true;
    case 7:
      out.insn = Make(nullptr, sd, sa, 0, 0, static_cast<uint32_t>(Simm16(w)));
      out.insn.fn =
          PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &Mulli<W.value>; });
      out.fwd_out = static_cast<int>(sd);
      return true;
    case 8:
      out.insn = Make(&Subfic, sd, sa, 0, 0, static_cast<uint32_t>(Simm16(w)));
      out.fwd_out = static_cast<int>(sd);
      return true;
    case 23: {
      const uint32_t mb = RC(w), me = (w >> 1) & 0x1F;
      const bool wrap = mb > me, rc = RcBit(w);
      HandlerFn fn = wrap ? (rc ? &Rlwnm<true, true> : &Rlwnm<true, false>)
                          : (rc ? &Rlwnm<false, true> : &Rlwnm<false, false>);
      out.insn = Make(fn, sa, sd, sb, 0, static_cast<uint32_t>(MaskBits32(mb, me)));
      out.fwd_out = static_cast<int>(sa);
      return true;
    }
    case 10:
    case 11: {
      const bool l = (w >> 21) & 1;
      const bool is_signed = Op(w) == 11;
      out.insn = MakePacked(nullptr, d >> 2, sa, Uimm16(w), 0);
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
        return is_signed ? (l ? &Cmp<int64_t, true, W.value> : &Cmp<int32_t, true, W.value>)
                         : (l ? &Cmp<uint64_t, true, W.value> : &Cmp<uint32_t, true, W.value>);
      });
      out.fwd_out = kFwdKeep;
      return true;
    }
    case 12:
      out.insn = Make(&Addic, sd, sa, 0, 0, static_cast<uint32_t>(Simm16(w)));
      out.fwd_out = static_cast<int>(sd);
      return true;
    case 13:
      out.insn = Make(&AddicRc, sd, sa, 0, 0, static_cast<uint32_t>(Simm16(w)));
      out.fwd_out = static_cast<int>(sd);
      return true;
    case 14:
    case 15: {
      const int32_t v = Op(w) == 14 ? Simm16(w) : static_cast<int32_t>(Uimm16(w) << 16);
      out.insn = a ? Make(nullptr, sd, sa, 0, 0, static_cast<uint32_t>(v))
                   : Make(&Li, sd, 0, 0, 0, static_cast<uint32_t>(v));
      if (a)
        out.insn.fn =
            PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &Addi<W.value>; });
      out.fwd_out = static_cast<int>(sd);
      return true;
    }
    case 16: {
      if (w & 1)
        return false;  // bcl
      const uint32_t bo = d, bi = a;
      const int32_t disp = Simm16(w & ~3u);
      out.has_target = true;
      out.target = (w & 2) ? static_cast<uint32_t>(disp) : pc + disp;
      if ((bo & 0x14) == 0x14) {
        out.jump = true;
        out.insn = Make(&Jump);
      } else if ((bo & 0x14) == 0x04) {
        out.insn = Make((bo & 0x08) ? &BranchCond<true> : &BranchCond<false>, 0, bi);
      } else if ((bo & 0x14) == 0x10) {
        out.insn = Make((bo & 0x02) ? &BranchCtr<false> : &BranchCtr<true>);
      } else {
        out.insn = Make(&BranchGeneric, 0, bi, bo);
      }
      out.fwd_out = kFwdKeep;
      return true;
    }
    case 18: {
      int32_t li = static_cast<int32_t>(w & 0x03FFFFFC);
      li = (li << 6) >> 6;
      const uint32_t target = (w & 2) ? static_cast<uint32_t>(li) : pc + li;
      if (w & 1) {
        const int idx = host_index(target);
        if (idx >= 0) {
          out.insn = MakePacked(&HostCall, 0, 0, static_cast<uint32_t>(idx), pc + 4);
          return true;
        }
        out.insn = Make(&CallDirect, 0, 0, 0, 0, pc + 4);
        Lowered j;
        j.jump = j.has_target = true;
        j.target = target;
        j.insn = Make(&Jump);
        extra.push_back(j);
        return true;
      }
      out.jump = out.has_target = true;
      out.target = target;
      out.insn = Make(&Jump);
      return true;
    }
    case 19: {
      const uint32_t xo = Xo10(w);
      if (xo == 16 || xo == 528) {
        const uint32_t bo = d, bi = a;
        const bool link = w & 1, always = (bo & 0x14) == 0x14;
        if (xo == 528 && !(bo & 0x04))
          return false;  // bcctr with ctr decrement is invalid
        HandlerFn fn;
        if (xo == 16) {
          if (always && link) {
            out.insn = Make(&IndirectPic<Src::kLr, true>, 0, 0, 0, 0, pc + 4);
            Lowered pic;
            const uint64_t init[2] = {kPicEmpty, kPicEmpty};
            std::memcpy(&pic.insn, init, sizeof(init));
            extra.push_back(pic);
            return true;
          }
          fn = always ? &Indirect<Src::kLr, false, false>
                      : (link ? &Indirect<Src::kLr, true, true> : &Indirect<Src::kLr, false, true>);
        } else {
          if (always) {
            out.insn = Make(link ? &IndirectPic<Src::kCtr, true> : &IndirectPic<Src::kCtr, false>,
                            0, 0, 0, 0, pc + 4);
            Lowered pic;
            const uint64_t init[2] = {kPicEmpty, kPicEmpty};
            std::memcpy(&pic.insn, init, sizeof(init));
            extra.push_back(pic);
            return true;
          }
          fn = link ? &Indirect<Src::kCtr, true, true> : &Indirect<Src::kCtr, false, true>;
        }
        out.insn = Make(fn, 0, bi, bo, 0, pc + 4);
        return true;
      }
      if (xo == 0) {
        out.insn = Make(&Mcrf, d >> 2, a >> 2);
        out.fwd_out = kFwdKeep;
        return true;
      }
      if (xo == 150) {  // isync
        out.insn = Make(&Nop);
        out.fwd_out = kFwdKeep;
        return true;
      }
      HandlerFn fn = nullptr;
      switch (xo) {
        case 257:
          fn = &CrLogic<CrOp::kAnd>;
          break;
        case 449:
          fn = &CrLogic<CrOp::kOr>;
          break;
        case 193:
          fn = &CrLogic<CrOp::kXor>;
          break;
        case 33:
          fn = &CrLogic<CrOp::kNor>;
          break;
        case 129:
          fn = &CrLogic<CrOp::kAndc>;
          break;
        case 417:
          fn = &CrLogic<CrOp::kOrc>;
          break;
        case 289:
          fn = &CrLogic<CrOp::kEqv>;
          break;
        case 225:
          fn = &CrLogic<CrOp::kNand>;
          break;
        default:
          return false;
      }
      out.insn = Make(fn, d, a, b);
      out.fwd_out = kFwdKeep;
      return true;
    }
    case 20:
    case 21: {
      const uint32_t sh = b, mb = RC(w), me = (w >> 1) & 0x1F;
      const uint64_t mask = MaskBits32(mb, me);
      const bool wrap = mb > me, rc = RcBit(w), ins = Op(w) == 20;
      // rlwinm/rlwimi: rS is bits 21-25, rA (the destination) bits 16-20.
      out.insn = Make(nullptr, sa, sd, sh, 0, static_cast<uint32_t>(mask));
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
        constexpr unsigned V = W.value;
        if (ins)
          return wrap ? (rc ? &Rlw<true, true, true, V> : &Rlw<true, true, false, V>)
                      : (rc ? &Rlw<true, false, true, V> : &Rlw<true, false, false, V>);
        return wrap ? (rc ? &Rlw<false, true, true, V> : &Rlw<false, true, false, V>)
                    : (rc ? &Rlw<false, false, true, V> : &Rlw<false, false, false, V>);
      });
      out.fwd_out = static_cast<int>(sa);
      return true;
    }
    case 24:
    case 25:
    case 26:
    case 27:
    case 28:
    case 29: {
      const bool shifted = Op(w) & 1;
      const uint32_t v = shifted ? Uimm16(w) << 16 : Uimm16(w);
      out.insn = Make(nullptr, sa, sd, 0, 0, v);
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
        return Op(w) <= 25   ? &LogicImm<ImmOp::kOr, W.value>
               : Op(w) <= 27 ? &LogicImm<ImmOp::kXor, W.value>
                             : &LogicImm<ImmOp::kAnd, W.value>;
      });
      out.fwd_out = static_cast<int>(sa);
      return true;
    }
    case 30: {
      const uint32_t kind = (w >> 2) & 7;
      const uint32_t sh = b | ((w >> 1) & 1) << 5;
      const uint32_t m = RC(w) | ((w >> 5) & 1) << 5;
      const bool rc = RcBit(w);
      HandlerFn fn = nullptr;
      out.fwd_out = static_cast<int>(sa);
      if (kind <= 1) {
        out.insn = Make(nullptr, sa, sd, sh, m);
        out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          return kind == 0 ? (rc ? &Rld<false, true, V> : &Rld<false, false, V>)
                           : (rc ? &Rld<true, true, V> : &Rld<true, false, V>);
        });
        return true;
      }
      if (kind == 2 || kind == 3) {  // rldic, rldimi: mask mb .. 63 - sh
        fn = kind == 2 ? (rc ? &RldMask<RldKind::kIc, true> : &RldMask<RldKind::kIc, false>)
                       : (rc ? &RldMask<RldKind::kImi, true> : &RldMask<RldKind::kImi, false>);
        out.insn = Make(fn, sa, sd, sh, m, 63 - sh);
        return true;
      }
      const uint32_t xo4 = (w >> 1) & 0xF;
      if (xo4 == 8)  // rldcl
        fn = rc ? &RldMask<RldKind::kCl, true> : &RldMask<RldKind::kCl, false>;
      else if (xo4 == 9)  // rldcr
        fn = rc ? &RldMask<RldKind::kCr, true> : &RldMask<RldKind::kCr, false>;
      else
        return false;
      out.insn = Make(fn, sa, sd, sb, m, m);
      return true;
    }
    case 31: {
      const uint32_t xo = Xo10(w);
      const bool rc = RcBit(w);
      if (xo == 0 || xo == 32) {
        const bool l = (w >> 21) & 1;
        out.insn = Make(nullptr, d >> 2, sa, sb);
        out.insn.fn = PickFwd<kFwRa, kFwRb>(fwd, out.insn, [&](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          return xo == 0 ? (l ? &Cmp<int64_t, false, V> : &Cmp<int32_t, false, V>)
                         : (l ? &Cmp<uint64_t, false, V> : &Cmp<uint32_t, false, V>);
        });
        out.fwd_out = kFwdKeep;
        return true;
      }
      if (!(w & 0x400) && AluFor<false, kFwNone>(xo & 0x1FF)) {
        out.insn = Make(nullptr, sd, sa, sb);
        out.insn.fn = PickFwd<kFwRa, kFwRb>(fwd, out.insn, [&](auto W) -> HandlerFn {
          return rc ? AluFor<true, W.value>(xo & 0x1FF) : AluFor<false, W.value>(xo & 0x1FF);
        });
        out.fwd_out = static_cast<int>(sd);
        return true;
      }
      if (LogicFor<false, kFwNone>(xo)) {
        // Logical X-forms write rA from rS (bits 21-25) and rB.
        out.insn = Make(nullptr, sa, sd, sb);
        out.insn.fn = PickFwd<kFwRa, kFwRb>(fwd, out.insn, [&](auto W) -> HandlerFn {
          return rc ? LogicFor<true, W.value>(xo) : LogicFor<false, W.value>(xo);
        });
        out.fwd_out = static_cast<int>(sa);
        return true;
      }
      if (((w >> 2) & 0x1FF) == 413) {  // sradi
        const uint32_t sh = b | ((w >> 1) & 1) << 5;
        out.insn = Make(rc ? &Sradi<true> : &Sradi<false>, sa, sd, sh);
        out.fwd_out = static_cast<int>(sa);
        return true;
      }
      switch (xo) {
        case 824: {
          const uint64_t m = b ? (0xFFFFFFFFu >> (32 - b)) : 0;
          out.insn = Make(nullptr, sa, sd, b, 0, static_cast<uint32_t>(m));
          out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
            return rc ? &Srawi<true, W.value> : &Srawi<false, W.value>;
          });
          out.fwd_out = static_cast<int>(sa);
          return true;
        }
        case 19:
          if ((w >> 20) & 1) {  // mfocrf: the first field the one hot FXM names
            const uint32_t fxm = (w >> 12) & 0xFF;
            out.insn = Make(&Mfocrf, sd, 0, 0, 0, fxm ? std::countl_zero(fxm) - 24 : 0);
          } else {
            out.insn = Make(&Mfcr, sd);
          }
          return true;
        case 4:   // tw
        case 68:  // td
          out.insn =
              d == 0 ? Make(&Nop) : Make(xo == 68 ? &TrapIf<true> : &TrapIf<false>, d, sa, sb, 0);
          return true;
        case 20:
          out.insn =
              Make(a ? &LoadReserve<uint32_t, false> : &LoadReserve<uint32_t, true>, sd, sa, sb);
          return true;
        case 84:
          out.insn =
              Make(a ? &LoadReserve<uint64_t, false> : &LoadReserve<uint64_t, true>, sd, sa, sb);
          return true;
        case 150:
          out.insn =
              Make(a ? &StoreConditional<uint32_t, false> : &StoreConditional<uint32_t, true>, sd,
                   sa, sb);
          return true;
        case 214:
          out.insn =
              Make(a ? &StoreConditional<uint64_t, false> : &StoreConditional<uint64_t, true>, sd,
                   sa, sb);
          return true;
        case 790:
          out.insn =
              Make(a ? &ByteReversed<uint16_t, false, false> : &ByteReversed<uint16_t, false, true>,
                   sd, sa, sb);
          return true;
        case 534:
          out.insn =
              Make(a ? &ByteReversed<uint32_t, false, false> : &ByteReversed<uint32_t, false, true>,
                   sd, sa, sb);
          return true;
        case 532:
          out.insn =
              Make(a ? &ByteReversed<uint64_t, false, false> : &ByteReversed<uint64_t, false, true>,
                   sd, sa, sb);
          return true;
        case 918:
          out.insn =
              Make(a ? &ByteReversed<uint16_t, true, false> : &ByteReversed<uint16_t, true, true>,
                   sd, sa, sb);
          return true;
        case 662:
          out.insn =
              Make(a ? &ByteReversed<uint32_t, true, false> : &ByteReversed<uint32_t, true, true>,
                   sd, sa, sb);
          return true;
        case 660:
          out.insn =
              Make(a ? &ByteReversed<uint64_t, true, false> : &ByteReversed<uint64_t, true, true>,
                   sd, sa, sb);
          return true;
        case 1014:  // dcbz, dcbz128
          out.insn = Make(a ? &Dcbz<false> : &Dcbz<true>, 0, sa, sb);
          return true;
        case 983:
          out.insn = Make(a ? &Stfiwx<false> : &Stfiwx<true>, d, sa, sb);
          return true;
        case 371: {
          const uint32_t spr = a | b << 5;
          if (spr != 268 && spr != 269)
            return false;
          out.insn = Make(spr == 269 ? &Mftb<true> : &Mftb<false>, sd);
          return true;
        }
        case 83:
          out.insn = Make(&Mfmsr, sd);
          return true;
        case 178:
          out.insn = Make(d == 13 ? &Mtmsrd<true> : &Mtmsrd<false>, 0, sd);
          return true;
        case 519:  // lvlx, lvlxl
        case 775:
        case 551:  // lvrx, lvrxl
        case 807:
        case 6:    // lvsl
        case 38:   // lvsr
        case 647:  // stvlx, stvlxl
        case 903:
        case 679:  // stvrx, stvrxl
        case 935:
        case 135:  // stvebx
        case 167:  // stvehx
        case 199:  // stvewx
          return LowerVecPartial(xo, d, sa, sb, a == 0, out);
        case 144:
          out.insn = Make(&Mtcrf, 0, sd, 0, 0, (w >> 12) & 0xFF);
          out.fwd_out = kFwdKeep;
          return true;
        case 339:
        case 467: {
          const uint32_t spr = a | b << 5;
          const bool to = xo == 467;
          if (spr == 1) {
            out.insn = Make(to ? &MoveXer<true> : &MoveXer<false>, sd, sd);
            return true;
          }
          if (spr != 8 && spr != 9)
            return false;
          out.insn = Make(nullptr, sd, sd);
          out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
            constexpr unsigned V = W.value;
            if (spr == 8)
              return to ? &MoveSpr<Spr::kLr, true, V> : &MoveSpr<Spr::kLr, false, kFwNone>;
            return to ? &MoveSpr<Spr::kCtr, true, V> : &MoveSpr<Spr::kCtr, false, kFwNone>;
          });
          out.fwd_out = to ? kFwdKeep : static_cast<int>(sd);
          return true;
        }
        case 598:  // sync, lwsync
          out.insn = Make((w >> 21) & 1 ? &Fence<false> : &Fence<true>);
          out.fwd_out = kFwdKeep;
          return true;
        case 854:  // eieio
          out.insn = Make(&Fence<true>);
          out.fwd_out = kFwdKeep;
          return true;
        case 278:  // dcbt
        case 246:  // dcbtst
        case 86:   // dcbf
        case 54:   // dcbst
        case 982:  // icbi
        case 470:  // dcbi
          out.insn = Make(&Nop);
          out.fwd_out = kFwdKeep;
          return true;
        default:
          return false;
      }
    }
    case 59:
    case 63: {
      const bool single = Op(w) == 59;
      if (RcBit(w))
        return false;
      const uint32_t xo5 = (w >> 1) & 0x1F;
      std::optional<Fp> fop;
      bool fsingle = false;
      switch (xo5) {
        case 18:
          fop = Fp::kDiv;
          fsingle = single;
          break;
        case 20:
          fop = Fp::kSub;
          fsingle = single;
          break;
        case 21:
          fop = Fp::kAdd;
          fsingle = single;
          break;
        case 25:
          fop = Fp::kMul;
          fsingle = single;
          break;
        case 28:
          fop = Fp::kMsub;
          fsingle = single;
          break;
        case 29:
          fop = Fp::kMadd;
          fsingle = single;
          break;
        case 30:
          fop = Fp::kNmsub;
          fsingle = single;
          break;
        case 31:
          fop = Fp::kNmadd;
          fsingle = single;
          break;
        case 23:
          if (!single)
            fop = Fp::kSel;
          break;
        case 22:
          fop = Fp::kSqrt;
          fsingle = single;
          break;
        case 24:
          if (single)
            fop = Fp::kRes;
          break;
        case 26:
          if (!single)
            fop = Fp::kRsqrte;
          break;
        default:
          break;
      }
      out.fwd_out = kFwdKeep;  // FPRs, FPSCR and CR fields only
      if (fop) {
        out.insn = Make(nullptr, d, a, b, RC(w));
        out.insn.fn = PickFwd<kFwRa, kFwRb, kFwRc>(
            ffwd, out.insn, [&](auto W) -> HandlerFn { return FpFor<W.value>(*fop, fsingle); });
        out.ffwd_out = static_cast<int>(d);
        return true;
      }
      if (single)
        return false;
      switch (Xo10(w)) {
        case 0:
        case 32:
          out.insn = Make(nullptr, d >> 2, a, b);
          out.insn.fn = PickFwd<kFwRa, kFwRb>(ffwd, out.insn,
                                              [](auto W) -> HandlerFn { return &Fcmp<W.value>; });
          out.ffwd_out = kFwdKeep;
          return true;
        case 12:
          fop = Fp::kRsp;
          break;
        case 14:
          fop = Fp::kCtiw;
          break;
        case 15:
          fop = Fp::kCtiwz;
          break;
        case 40:
          fop = Fp::kNeg;
          break;
        case 72:
          fop = Fp::kMr;
          break;
        case 136:
          fop = Fp::kNabs;
          break;
        case 264:
          fop = Fp::kAbs;
          break;
        case 814:
          fop = Fp::kCtid;
          break;
        case 815:
          fop = Fp::kCtidz;
          break;
        case 846:
          fop = Fp::kCfid;
          break;
        case 583:
          out.insn = Make(&Mffs, d);
          return true;
        case 711: {
          const uint32_t fm = (w >> 17) & 0xFF;
          uint32_t mask = 0;
          for (int j = 0; j < 8; ++j)
            if (fm & (1u << j))
              mask |= 0xFu << (4 * j);
          out.insn = Make(&Mtfsf, 0, 0, b, 0, mask);
          return true;
        }
        default:
          return false;
      }
      out.insn = Make(nullptr, d, 0, b);
      out.insn.fn = PickFwd<kFwRb>(
          ffwd, out.insn, [&](auto W) -> HandlerFn { return FpFor<W.value>(*fop, false); });
      out.ffwd_out = static_cast<int>(d);
      return true;
    }
    case 4: {
      const uint32_t xo6 = w & 0x3F;
      if (xo6 == 46 || xo6 == 47 || xo6 == 43) {
        // VA form: vD, vA, vB, vC. vmaddfp is vA * vC + vB.
        const uint32_t c = RC(w);
        if (xo6 == 43)
          out.insn = Make(&VecArith<Vec::kPerm>, d, a, b, c);
        if (xo6 == 46)
          out.insn = Make(&VecArith<Vec::kMadd>, d, a, c, b);
        if (xo6 == 47)
          out.insn = Make(&VecArith<Vec::kNmsub>, d, a, c, b);
        return true;
      }
      switch (w & 0x7F3) {  // VMX128 partial loads and stores map to the op 31 forms
        case 0x403:         // lvlx128, lvlxl128
        case 0x603:
          return LowerVecPartial(519, VD128(w), sa, sb, a == 0, out);
        case 0x443:  // lvrx128, lvrxl128
        case 0x643:
          return LowerVecPartial(551, VD128(w), sa, sb, a == 0, out);
        case 0x003:
          return LowerVecPartial(6, VD128(w), sa, sb, a == 0, out);
        case 0x043:
          return LowerVecPartial(38, VD128(w), sa, sb, a == 0, out);
        case 0x503:  // stvlx128, stvlxl128
        case 0x703:
          return LowerVecPartial(647, VD128(w), sa, sb, a == 0, out);
        case 0x543:  // stvrx128, stvrxl128
        case 0x743:
          return LowerVecPartial(679, VD128(w), sa, sb, a == 0, out);
        case 0x183:  // stvewx128
          return LowerVecPartial(199, VD128(w), sa, sb, a == 0, out);
        default:
          break;
      }
      if ((w & 0x7F3) == 0x0C3 || (w & 0x7F3) == 0x1C3 || (w & 0x7F3) == 0x2C3 ||
          (w & 0x7F3) == 0x3C3 || (w & 0x7F3) == 0x083) {  // lvx128, stvx128, the l forms, lvewx128
        const bool st = (w & 0x7F3) == 0x1C3 || (w & 0x7F3) == 0x3C3;
        HandlerFn fn = st ? (a ? &VecMem<true, false> : &VecMem<true, true>)
                          : (a ? &VecMem<false, false> : &VecMem<false, true>);
        out.insn = Make(fn, VD128(w), sa, sb);
        return true;
      }
      HandlerFn fn = nullptr;
      switch (w & 0x7FF) {
        case 10:
          fn = &VecArith<Vec::kAdd>;
          break;
        case 74:
          fn = &VecArith<Vec::kSub>;
          break;
        case 1028:
          fn = &VecArith<Vec::kAnd>;
          break;
        case 1092:
          fn = &VecArith<Vec::kAndc>;
          break;
        case 1156:
          fn = &VecArith<Vec::kOr>;
          break;
        case 1220:
          fn = &VecArith<Vec::kXor>;
          break;
        case 652: {
          static constexpr HandlerFn kSplat[] = {&Vspltw<0>, &Vspltw<1>, &Vspltw<2>, &Vspltw<3>};
          out.insn = Make(kSplat[a & 3], d, 0, b);
          return true;
        }
        default:
          return LowerVmx(w, out);
      }
      out.insn = Make(fn, d, a, b);
      return true;
    }
    case 5: {
      const uint32_t vd = VD128(w), va = VA128(w), vb = VB128(w);
      if ((w & 0x210) == 0) {  // vperm128, vC in bits 6-8
        out.insn = Make(&VecArith<Vec::kPerm>, vd, va, vb, (w >> 6) & 7);
        return true;
      }
      switch (w & 0x3D0) {
        case 0x010:
          out.insn = Make(&VecArith<Vec::kAdd>, vd, va, vb);
          return true;
        case 0x050:
          out.insn = Make(&VecArith<Vec::kSub>, vd, va, vb);
          return true;
        case 0x090:
          out.insn = Make(&VecArith<Vec::kMul>, vd, va, vb);
          return true;
        case 0x0D0:
          out.insn = Make(&VecArith<Vec::kMadd>, vd, va, vb, vd);
          return true;
        case 0x110:
          out.insn = Make(&VecArith<Vec::kMadd>, vd, va, vd, vb);
          return true;
        case 0x150:
          out.insn = Make(&VecArith<Vec::kNmsub>, vd, va, vb, vd);
          return true;
        case 0x1D0:
          out.insn = Make(&VecArith<Vec::kDot4>, vd, va, vb);
          return true;
        case 0x210:
          out.insn = Make(&VecArith<Vec::kAnd>, vd, va, vb);
          return true;
        case 0x250:
          out.insn = Make(&VecArith<Vec::kAndc>, vd, va, vb);
          return true;
        case 0x290:
          out.insn = Make(&VecArith<Vec::kNor>, vd, va, vb);
          return true;
        case 0x2D0:
          out.insn = Make(&VecArith<Vec::kOr>, vd, va, vb);
          return true;
        case 0x310:
          out.insn = Make(&VecArith<Vec::kXor>, vd, va, vb);
          return true;
        default:
          return LowerVmx(w, out);
      }
    }
    case 6:
      return LowerVmx(w, out);
    default:
      return false;
  }
}

/** Branch target of a relative bc/b without link, or nullopt. */
int FfwdAfter(int ffwd, uint32_t w, const Lowered& l) {
  const uint32_t op = Op(w), xo = Xo10(w);
  const bool fp_load =
      (op >= 48 && op <= 51) || (op == 31 && (xo == 535 || xo == 567 || xo == 599 || xo == 631));
  if (fp_load || op == 59 || op == 63)
    return FwdAfter(ffwd, l.ffwd_out);
  if (op == 2 || op == 3 || op == 17 || op == 18 || op == 19 || (op == 31 && (xo == 4 || xo == 68)))
    return kFwdUnknown;
  return ffwd;
}

bool BranchTarget(uint32_t w, uint32_t pc, uint32_t& target) {
  if (Op(w) == 16 && !(w & 2)) {
    target = pc + Simm16(w & ~3u);
    return true;
  }
  if (Op(w) == 18 && !(w & 2) && !(w & 1)) {
    int32_t li = static_cast<int32_t>(w & 0x03FFFFFC);
    target = pc + ((li << 6) >> 6);
    return true;
  }
  return false;
}

bool LinksReturn(uint32_t w) {
  return (Op(w) == 18 && (w & 1)) || (Op(w) == 19 && (Xo10(w) == 16 || Xo10(w) == 528) && (w & 1));
}

bool EndsRegion(uint32_t w) {
  if (Op(w) == 18)
    return !(w & 1);
  if (Op(w) == 16)
    return (RD(w) & 0x14) == 0x14 && !(w & 1);
  if (Op(w) == 19 && (Xo10(w) == 16 || Xo10(w) == 528))
    return (RD(w) & 0x14) == 0x14 && !(w & 1);
  return false;
}

/** Fuses words w0 and w1. Returns false if no superinstruction covers the pair. */
template <unsigned W>
HandlerFn CmpBranchFor(bool is_signed, bool imm, unsigned bit, bool sense) {
  using Fn = HandlerFn;
  // [signed][imm][bit][sense]
  static constexpr Fn kTable[2][2][3][2] = {
      {{{&CmpBranch<uint32_t, false, 0, false, W>, &CmpBranch<uint32_t, false, 0, true, W>},
        {&CmpBranch<uint32_t, false, 1, false, W>, &CmpBranch<uint32_t, false, 1, true, W>},
        {&CmpBranch<uint32_t, false, 2, false, W>, &CmpBranch<uint32_t, false, 2, true, W>}},
       {{&CmpBranch<uint32_t, true, 0, false, W>, &CmpBranch<uint32_t, true, 0, true, W>},
        {&CmpBranch<uint32_t, true, 1, false, W>, &CmpBranch<uint32_t, true, 1, true, W>},
        {&CmpBranch<uint32_t, true, 2, false, W>, &CmpBranch<uint32_t, true, 2, true, W>}}},
      {{{&CmpBranch<int32_t, false, 0, false, W>, &CmpBranch<int32_t, false, 0, true, W>},
        {&CmpBranch<int32_t, false, 1, false, W>, &CmpBranch<int32_t, false, 1, true, W>},
        {&CmpBranch<int32_t, false, 2, false, W>, &CmpBranch<int32_t, false, 2, true, W>}},
       {{&CmpBranch<int32_t, true, 0, false, W>, &CmpBranch<int32_t, true, 0, true, W>},
        {&CmpBranch<int32_t, true, 1, false, W>, &CmpBranch<int32_t, true, 1, true, W>},
        {&CmpBranch<int32_t, true, 2, false, W>, &CmpBranch<int32_t, true, 2, true, W>}}}};
  return kTable[is_signed][imm][bit][sense];
}

/**
 * Fuses words w0, w1 and w2 into a wide record, out then op. Returns false if no superinstruction
 * covers the triple.
 */
/**
 * Matches a self-contained sentinel scan loop starting at words[i]:
 *   lbzu/lhzu/lwzu rV, disp(rP) ; cmp(l)wi crF, rV, imm ; beq/bne exit ; [0..2 ALU ops] ; b loop
 * (or 3-insn lbzu/lhzu/lwzu ; cmp(l)wi ; bne/beq loop).
 * On success writes wide record (out, op) and sets consumed to the number of guest words fused.
 */
bool TryFuseScanLoop(const std::vector<uint32_t>& words, const std::vector<bool>& leader, size_t i,
                     uint32_t pc0, Lowered& out, Lowered& op, size_t& consumed) {
  const size_t n = words.size();
  if (i + 2 >= n || leader[i + 1] || leader[i + 2])
    return false;
  const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2];
  const uint32_t op0 = Op(w0);
  // Pointer-chasing loop: lwz rP, disp(rP) ; cmp(l)wi crF, rP, imm ; bne/beq ...
  if (op0 == 32 && RA(w0) != 0 && RD(w0) == RA(w0) && (Op(w1) == 10 || Op(w1) == 11) &&
      !((w1 >> 21) & 1) && RA(w1) == RD(w0) && Op(w2) == 16 && !(w2 & 3) &&
      (RD(w2) & 0x14) == 0x04) {
    const uint32_t crf = RD(w1) >> 2, bi = RA(w2);
    if (bi >> 2 == crf && (bi & 3) == 2) {
      const bool is_signed = Op(w1) == 11;
      const bool w2_sense = (RD(w2) & 0x08) != 0;
      const uint32_t w2_target = pc0 + 8 + Simm16(w2 & ~3u);
      const uint32_t rP = RD(w0);
      auto is_back = [&](size_t idx) {
        if (idx >= n)
          return false;
        const uint32_t w = words[idx];
        if (Op(w) != 18 || (w & 3))
          return false;
        int32_t li = static_cast<int32_t>(w & 0x03FFFFFC);
        li = (li << 6) >> 6;
        return pc0 + static_cast<uint32_t>(4 * (idx - i)) + li == pc0;
      };
      auto emit_ptr = [&](bool count, bool sense_exit, uint32_t rC, uint32_t step16,
                          uint32_t exit_t, size_t cnt) {
        out = Lowered{};
        HandlerFn fn = count ? (sense_exit ? &PtrChaseLoop<true, true> : &PtrChaseLoop<true, false>)
                             : (sense_exit ? &PtrChaseLoop<false, true>
                                           : &PtrChaseLoop<false, false>);
        out.insn = Make(fn, GprSlot(rP), count ? GprSlot(rC) : 0u, crf | (is_signed ? 0x10u : 0u),
                        count ? 1u : 0u, Uimm16(w0) | (Uimm16(w1) << 16));
        out.fwd_out = kFwdUnknown;
        out.ffwd_out = kFwdKeep;
        op = Lowered{};
        op.insn = Make(&Fault, step16 & 0xFF, (step16 >> 8) & 0xFF, 0, 0, 0);
        op.has_target = true;
        op.target = exit_t;
        consumed = cnt;
        return true;
      };
      if (w2_target == pc0)
        return emit_ptr(false, !w2_sense, 0, 0, pc0 + 12, 3);
      if (i + 3 < n && !leader[i + 3] && is_back(i + 3))
        return emit_ptr(false, w2_sense, 0, 0, w2_target, 4);
      if (i + 4 < n && !leader[i + 3] && !leader[i + 4] && is_back(i + 4)) {
        const uint32_t w3 = words[i + 3];
        if (Op(w3) == 14 && RA(w3) != 0 && RD(w3) == RA(w3) && RD(w3) != rP)
          return emit_ptr(true, w2_sense, RD(w3), Uimm16(w3), w2_target, 5);
      }
    }
    // Also match post-increment scan: lbz/lhz/lwz rV, d(rP) ; addi rP, rP, step ; cmp(l)wi crF, rV, imm ; bne/beq loop
    if ((op0 == 34 || op0 == 40 || op0 == 32) && i + 3 < n && !leader[i + 3]) {
      const uint32_t w3 = words[i + 3];
      const uint32_t rV = RD(w0), rP = RA(w0);
      if (rP != 0 && rV != rP && Op(w1) == 14 && RD(w1) == rP && RA(w1) == rP &&
          (Op(w2) == 10 || Op(w2) == 11) && !((w2 >> 21) & 1) && RA(w2) == rV && Op(w3) == 16 &&
          !(w3 & 3) && (RD(w3) & 0x14) == 0x04) {
        const uint32_t scrf = RD(w2) >> 2, sbi = RA(w3);
        if (sbi >> 2 == scrf && (sbi & 3) == 2 && pc0 + 12 + Simm16(w3 & ~3u) == pc0) {
          const bool is_signed = Op(w2) == 11;
          const bool sense_exit = (RD(w3) & 0x08) == 0;  // bne loop -> exit on eq
          HandlerFn fn = nullptr;
          if (op0 == 34)
            fn = sense_exit ? &ScanStepLoop<uint8_t, true> : &ScanStepLoop<uint8_t, false>;
          else if (op0 == 40)
            fn = sense_exit ? &ScanStepLoop<uint16_t, true> : &ScanStepLoop<uint16_t, false>;
          else
            fn = sense_exit ? &ScanStepLoop<uint32_t, true> : &ScanStepLoop<uint32_t, false>;
          out = Lowered{};
          out.insn = Make(fn, GprSlot(rV), GprSlot(rP), scrf | (is_signed ? 0x10u : 0u),
                          sense_exit ? 1u : 0u, Uimm16(w1) | (Uimm16(w2) << 16));
          out.fwd_out = static_cast<int>(GprSlot(rP));
          out.ffwd_out = kFwdKeep;
          op = Lowered{};
          const uint32_t d16 = Uimm16(w0);
          op.insn = Make(&Fault, d16 & 0xFF, (d16 >> 8) & 0xFF, 0, 0, 0);
          consumed = 4;
          return true;
        }
      }
    }
    return false;
  }
  if (op0 != 35 && op0 != 41 && op0 != 33)
    return false;
  const uint32_t rV = RD(w0), rP = RA(w0);
  if (rP == 0 || rV == rP)
    return false;
  if ((Op(w1) != 10 && Op(w1) != 11) || ((w1 >> 21) & 1) || RA(w1) != rV)
    return false;
  if (Op(w2) != 16 || (w2 & 3) || (RD(w2) & 0x14) != 0x04)
    return false;
  const uint32_t crf = RD(w1) >> 2, bi = RA(w2);
  if (bi >> 2 != crf || (bi & 3) != 2)  // eq bit only
    return false;
  const bool is_signed = Op(w1) == 11;
  const bool w2_sense = (RD(w2) & 0x08) != 0;  // true=beq, false=bne
  const uint32_t w2_target = pc0 + 8 + Simm16(w2 & ~3u);

  const auto pair_op = [](uint32_t w, uint32_t& d, uint32_t& s1, uint32_t& s2) {
    if (Op(w) != 31 || RcBit(w) || (w & 0x400))
      return -1;
    const uint32_t xo = Xo10(w);
    const int k = xo == 266 ? 0 : xo == 235 ? 1 : xo == 28 ? 2 : xo == 444 ? 3 : xo == 316 ? 4 : -1;
    const bool logical = k >= 2;
    d = logical ? RA(w) : RD(w);
    s1 = logical ? RD(w) : RA(w);
    s2 = RB(w);
    return k;
  };
  const auto is_back_b = [&](size_t idx) {
    if (idx >= n)
      return false;
    const uint32_t w = words[idx];
    if (Op(w) != 18 || (w & 3))
      return false;
    int32_t li = static_cast<int32_t>(w & 0x03FFFFFC);
    li = (li << 6) >> 6;
    const uint32_t b_pc = pc0 + static_cast<uint32_t>(4 * (idx - i));
    return b_pc + li == pc0;
  };

  auto emit = [&](HandlerFn fn, unsigned ops, bool sense_exit, uint32_t rD, uint32_t rK, int k1,
                  int k2, uint32_t exit_target, size_t count) {
    out = Lowered{};
    out.insn = Make(fn, GprSlot(rV), GprSlot(rP), crf | (is_signed ? 0x10u : 0u),
                    ops >= 1 ? GprSlot(rD) : 0u, Uimm16(w0) | (Uimm16(w1) << 16));
    out.fwd_out = kFwdUnknown;
    out.ffwd_out = kFwdKeep;
    op = Lowered{};
    op.insn = Make(&Fault, ops == 2 ? GprSlot(rK) : 0u, ops | (sense_exit ? 0x10u : 0u),
                   (k1 >= 0 ? static_cast<uint32_t>(k1) : 0u) |
                       ((k2 >= 0 ? static_cast<uint32_t>(k2) : 0u) << 4),
                   0, 0);
    op.has_target = true;
    op.target = exit_target;
    consumed = count;
    return true;
  };

  // Case A: 3-insn tight scan (lbzu/lhzu/lwzu ; cmp(l)wi ; bne/beq loop)
  if (w2_target == pc0) {
    const bool sense_exit = !w2_sense;
    HandlerFn fn = nullptr;
    if (op0 == 35)
      fn = sense_exit ? &ScanAluLoop<uint8_t, 0, Alu::kAdd, Alu::kAdd, true>
                      : &ScanAluLoop<uint8_t, 0, Alu::kAdd, Alu::kAdd, false>;
    else if (op0 == 41)
      fn = sense_exit ? &ScanAluLoop<uint16_t, 0, Alu::kAdd, Alu::kAdd, true>
                      : &ScanAluLoop<uint16_t, 0, Alu::kAdd, Alu::kAdd, false>;
    else
      fn = sense_exit ? &ScanAluLoop<uint32_t, 0, Alu::kAdd, Alu::kAdd, true>
                      : &ScanAluLoop<uint32_t, 0, Alu::kAdd, Alu::kAdd, false>;
    return emit(fn, 0, sense_exit, 0, 0, 0, 0, pc0 + 12, 3);
  }

  // Case B: 4-insn scan (lbzu/lhzu/lwzu ; cmp(l)wi ; beq/bne exit ; b loop)
  if (i + 3 < n && !leader[i + 3] && is_back_b(i + 3)) {
    const bool sense_exit = w2_sense;
    HandlerFn fn = nullptr;
    if (op0 == 35)
      fn = sense_exit ? &ScanAluLoop<uint8_t, 0, Alu::kAdd, Alu::kAdd, true>
                      : &ScanAluLoop<uint8_t, 0, Alu::kAdd, Alu::kAdd, false>;
    else if (op0 == 41)
      fn = sense_exit ? &ScanAluLoop<uint16_t, 0, Alu::kAdd, Alu::kAdd, true>
                      : &ScanAluLoop<uint16_t, 0, Alu::kAdd, Alu::kAdd, false>;
    else
      fn = sense_exit ? &ScanAluLoop<uint32_t, 0, Alu::kAdd, Alu::kAdd, true>
                      : &ScanAluLoop<uint32_t, 0, Alu::kAdd, Alu::kAdd, false>;
    return emit(fn, 0, sense_exit, 0, 0, 0, 0, w2_target, 4);
  }

  // Case C: 5-insn 1-ALU scan (lbzu/lwzu ; cmp(l)wi ; beq/bne exit ; op1 rD,rD,rV ; b loop)
  if (i + 4 < n && !leader[i + 3] && !leader[i + 4] && is_back_b(i + 4) &&
      (op0 == 35 || op0 == 33)) {
    uint32_t d1, a1, b1;
    const int k1 = pair_op(words[i + 3], d1, a1, b1);
    if (k1 >= 0 && k1 != 1 && d1 != rP && d1 != rV &&
        ((a1 == d1 && b1 == rV) || (b1 == d1 && a1 == rV))) {
      const bool sense_exit = w2_sense;
      const auto pick1 = [&](auto tag) -> HandlerFn {
        using T = decltype(tag);
        static constexpr HandlerFn kT[5][2] = {
            {&ScanAluLoop<T, 1, Alu::kAdd, Alu::kAdd, false>,
             &ScanAluLoop<T, 1, Alu::kAdd, Alu::kAdd, true>},
            {nullptr, nullptr},
            {&ScanAluLoop<T, 1, Alu::kAnd, Alu::kAdd, false>,
             &ScanAluLoop<T, 1, Alu::kAnd, Alu::kAdd, true>},
            {&ScanAluLoop<T, 1, Alu::kOr, Alu::kAdd, false>,
             &ScanAluLoop<T, 1, Alu::kOr, Alu::kAdd, true>},
            {&ScanAluLoop<T, 1, Alu::kXor, Alu::kAdd, false>,
             &ScanAluLoop<T, 1, Alu::kXor, Alu::kAdd, true>}};
        return kT[k1][sense_exit];
      };
      HandlerFn fn = op0 == 35 ? pick1(uint8_t{}) : pick1(uint32_t{});
      if (fn)
        return emit(fn, 1, sense_exit, d1, 0, k1, 0, w2_target, 5);
    }
  }

  // Case D: 6-insn 2-ALU scan (lbzu ; cmp(l)wi ; beq/bne exit ; op1 rD,rD,rV ; op2 rD,rD,rK ; b)
  if (i + 5 < n && !leader[i + 3] && !leader[i + 4] && !leader[i + 5] && is_back_b(i + 5) &&
      op0 == 35) {
    uint32_t d1, a1, b1, d2, a2, b2;
    const int k1 = pair_op(words[i + 3], d1, a1, b1);
    const int k2 = pair_op(words[i + 4], d2, a2, b2);
    if ((k1 == 0 || k1 == 4) && (k2 == 0 || k2 == 1 || k2 == 4) && d1 != rP && d1 != rV &&
        ((a1 == d1 && b1 == rV) || (b1 == d1 && a1 == rV)) && d2 == d1 &&
        ((a2 == d1) != (b2 == d1))) {
      const uint32_t rK = a2 == d1 ? b2 : a2;
      if (rK != rP && rK != rV && rK != d1) {
        const bool sense_exit = w2_sense;
        const int i1 = k1 == 0 ? 0 : 1;
        const int i2 = k2 == 0 ? 0 : k2 == 1 ? 1 : 2;
        static constexpr HandlerFn kT[2][3][2] = {
            {{&ScanAluLoop<uint8_t, 2, Alu::kAdd, Alu::kAdd, false>,
              &ScanAluLoop<uint8_t, 2, Alu::kAdd, Alu::kAdd, true>},
             {&ScanAluLoop<uint8_t, 2, Alu::kAdd, Alu::kMullw, false>,
              &ScanAluLoop<uint8_t, 2, Alu::kAdd, Alu::kMullw, true>},
             {&ScanAluLoop<uint8_t, 2, Alu::kAdd, Alu::kXor, false>,
              &ScanAluLoop<uint8_t, 2, Alu::kAdd, Alu::kXor, true>}},
            {{&ScanAluLoop<uint8_t, 2, Alu::kXor, Alu::kAdd, false>,
              &ScanAluLoop<uint8_t, 2, Alu::kXor, Alu::kAdd, true>},
             {&ScanAluLoop<uint8_t, 2, Alu::kXor, Alu::kMullw, false>,
              &ScanAluLoop<uint8_t, 2, Alu::kXor, Alu::kMullw, true>},
             {&ScanAluLoop<uint8_t, 2, Alu::kXor, Alu::kXor, false>,
              &ScanAluLoop<uint8_t, 2, Alu::kXor, Alu::kXor, true>}}};
        return emit(kT[i1][i2][sense_exit], 2, sense_exit, d1, rK, k1, k2, w2_target, 6);
      }
    }
  }
  return false;
}

/**
 * Matches a self-contained counted bdnz struct-walk + table-gather + stream-store + writeback loop
 * (16 insns -> 3-record wide op) starting at words[i].
 */
bool TryFuseCountedStructLoop(const std::vector<uint32_t>& words, const std::vector<bool>& leader,
                              size_t i, uint32_t pc0, Lowered& out, Lowered& op1, Lowered& op2,
                              size_t& consumed) {
  const size_t n = words.size();
  if (i + 15 >= n)
    return false;
  for (size_t k = 1; k < 16; ++k) {
    if (leader[i + k])
      return false;
  }
  const auto pair_op = [](uint32_t w, uint32_t& d, uint32_t& s1, uint32_t& s2) {
    if (Op(w) != 31 || RcBit(w) || (w & 0x400))
      return -1;
    const uint32_t xo = Xo10(w);
    const int k = xo == 266 ? 0 : xo == 235 ? 1 : xo == 28 ? 2 : xo == 444 ? 3 : xo == 316 ? 4 : -1;
    const bool logical = k >= 2;
    d = logical ? RA(w) : RD(w);
    s1 = logical ? RD(w) : RA(w);
    s2 = RB(w);
    return k;
  };
  const auto load_kind = [](uint32_t w) -> int {
    const uint32_t o = Op(w);
    return o == 34 ? 0 : o == 40 ? 1 : o == 32 ? 2 : -1;
  };
  const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2], w3 = words[i + 3];
  const uint32_t w4 = words[i + 4], w5 = words[i + 5], w6 = words[i + 6];
  const uint32_t w7 = words[i + 7], w8 = words[i + 8];
  const uint32_t w9 = words[i + 9], w10 = words[i + 10], w11 = words[i + 11];
  const uint32_t w12 = words[i + 12], w13 = words[i + 13], w14 = words[i + 14], w15 = words[i + 15];

  // w15: bdnz pc0
  if (Op(w15) != 16 || (w15 & 3) || (RD(w15) & 0x16) != 0x10)
    return false;
  if (pc0 + 60u + Simm16(w15 & ~3u) != pc0)
    return false;

  // w0..w3: 4 loads off rP
  const int k0 = load_kind(w0), k1 = load_kind(w1), k2 = load_kind(w2), k3 = load_kind(w3);
  const uint32_t rP = RA(w0);
  const int32_t o0 = Simm16(w0), o1 = Simm16(w1), o2 = Simm16(w2), o3 = Simm16(w3);
  if (k0 != 2 || k1 != 2 || rP == 0 || RA(w1) != rP || RA(w2) != rP || RA(w3) != rP ||
      !((k2 == 2 && k3 == 2) || (k2 == 1 && (k3 == 0 || k3 == 1))) || o0 < 0 || o0 > 240 ||
      o1 < 0 || o1 > 240 || o2 < 0 || o2 > 240 || o3 < 0 || o3 > 240)
    return false;
  const uint32_t d0 = RD(w0), d1 = RD(w1), d2 = RD(w2), d3 = RD(w3);

  // w4..w6: op1 d0,d0,d1 ; rlwinm d0,d0,sh1 ; op2 d0,d0,d2
  uint32_t md4, ma4, mb4, md6, ma6, mb6;
  const int c4 = pair_op(w4, md4, ma4, mb4), c6 = pair_op(w6, md6, ma6, mb6);
  if (!((c4 == 0 || c4 == 4) && md4 == d0 &&
        ((ma4 == d0 && mb4 == d1) || (mb4 == d0 && ma4 == d1)) && Op(w5) == 21 && !RcBit(w5) &&
        RC(w5) <= ((w5 >> 1) & 0x1F) && RD(w5) == d0 && RA(w5) == d0 &&
        (c6 == 0 || c6 == 4) && md6 == d0 &&
        ((ma6 == d0 && mb6 == d2) || (mb6 == d0 && ma6 == d2))))
    return false;

  // w7..w8: rlwinm rT,d0,sh2,mask2 ; lwzx rG,rTbl,rT
  if (Op(w7) != 21 || RcBit(w7) || RC(w7) > ((w7 >> 1) & 0x1F) || RD(w7) != d0 || Op(w8) != 31 ||
      RcBit(w8) || (w8 & 0x400) || Xo10(w8) != 23 || RA(w8) == 0)
    return false;
  const uint32_t rT = RA(w7), rG = RD(w8);
  if (RA(w8) != rT && RB(w8) != rT)
    return false;
  const uint32_t rTbl = RB(w8) == rT ? RA(w8) : RB(w8);

  // w9..w11: op3 d0,d0,rG ; op4 d0,d0,d3 ; stw/stwu d0,disp_out(rOut)
  uint32_t md9, ma9, mb9, md10, ma10, mb10;
  const int c9 = pair_op(w9, md9, ma9, mb9), c10 = pair_op(w10, md10, ma10, mb10);
  if (!((c9 == 0 || c9 == 4) && md9 == d0 &&
        ((ma9 == d0 && mb9 == rG) || (mb9 == d0 && ma9 == rG)) && (c10 == 0 || c10 == 1) &&
        md10 == d0 && ((ma10 == d0 && mb10 == d3) || (mb10 == d0 && ma10 == d3)) &&
        (Op(w11) == 36 || Op(w11) == 37) && RD(w11) == d0 && RA(w11) != 0))
    return false;
  const uint32_t rOut = RA(w11);
  const bool upd = Op(w11) == 37;

  // w12..w14: op5 rAcc,rAcc,d0 ; stw rAcc,disp_wb(rP) ; addi rP,rP,stride
  uint32_t md12, ma12, mb12;
  const int c12 = pair_op(w12, md12, ma12, mb12);
  if (!((c12 == 0 || c12 == 4) && ((ma12 == md12 && mb12 == d0) || (mb12 == md12 && ma12 == d0)) &&
        Op(w13) == 36 && RD(w13) == md12 && RA(w13) == rP && Op(w14) == 14 && RD(w14) == rP &&
        RA(w14) == rP))
    return false;
  const uint32_t rAcc = md12;
  const int32_t disp_wb = Simm16(w13);
  if (disp_wb < 0 || disp_wb > 240)
    return false;

  // Verify pairwise distinctness of all distinct register roles (rT == rG is allowed).
  const uint32_t regs[] = {rP, d0, d1, d2, d3, rTbl, rOut, rAcc, rG};
  for (size_t a = 0; a < std::size(regs); ++a)
    for (size_t b = a + 1; b < std::size(regs); ++b)
      if (regs[a] == regs[b])
        return false;
  if (rT != rG) {
    for (uint32_t r : regs)
      if (rT == r)
        return false;
  }

  // Pick hot specialization for common op tuples.
  auto pick_fn = [&](auto t2, auto t3) -> HandlerFn {
    using T2 = decltype(t2);
    using T3 = decltype(t3);
    if (c4 == 0 && c6 == 4 && c9 == 0 && c10 == 1 && c12 == 0)
      return upd ? &CountedStructLoop<T2, T3, Alu::kAdd, Alu::kXor, Alu::kAdd, Alu::kMullw,
                                      Alu::kAdd, true>
                 : &CountedStructLoop<T2, T3, Alu::kAdd, Alu::kXor, Alu::kAdd, Alu::kMullw,
                                      Alu::kAdd, false>;
    if (c4 == 0 && c6 == 0 && c9 == 0 && c10 == 0 && c12 == 0)
      return upd ? &CountedStructLoop<T2, T3, Alu::kAdd, Alu::kAdd, Alu::kAdd, Alu::kAdd,
                                      Alu::kAdd, true>
                 : &CountedStructLoop<T2, T3, Alu::kAdd, Alu::kAdd, Alu::kAdd, Alu::kAdd,
                                      Alu::kAdd, false>;
    if (c4 == 4 && c6 == 4 && c9 == 4 && c10 == 1 && c12 == 4)
      return upd ? &CountedStructLoop<T2, T3, Alu::kXor, Alu::kXor, Alu::kXor, Alu::kMullw,
                                      Alu::kXor, true>
                 : &CountedStructLoop<T2, T3, Alu::kXor, Alu::kXor, Alu::kXor, Alu::kMullw,
                                      Alu::kXor, false>;
    return nullptr;
  };
  HandlerFn fn = k2 == 2 ? pick_fn(uint32_t{}, uint32_t{})
                 : k3 == 0 ? pick_fn(uint16_t{}, uint8_t{})
                           : pick_fn(uint16_t{}, uint16_t{});
  if (!fn)
    return false;

  const uint32_t mask1 = static_cast<uint32_t>(MaskBits32(RC(w5), (w5 >> 1) & 0x1F));
  const uint32_t mask2 = static_cast<uint32_t>(MaskBits32(RC(w7), (w7 >> 1) & 0x1F));
  const uint32_t end0 = static_cast<uint32_t>(o0) + 4u;
  const uint32_t end1 = static_cast<uint32_t>(o1) + 4u;
  const uint32_t end2 = static_cast<uint32_t>(o2) + (k2 == 2 ? 4u : 2u);
  const uint32_t end3 = static_cast<uint32_t>(o3) + (k3 == 2 ? 4u : k3 == 1 ? 2u : 1u);
  const uint32_t end_wb = static_cast<uint32_t>(disp_wb) + 4u;
  const uint32_t max_end = std::max({end0, end1, end2, end3, end_wb});

  out = Lowered{};
  out.insn = Make(fn, GprSlot(d0), GprSlot(rP), GprSlot(d1), GprSlot(d2), mask1);
  out.fwd_out = static_cast<int>(GprSlot(rP));
  out.ffwd_out = kFwdKeep;

  uint8_t m1[16] = {
      GprSlot(d3),   GprSlot(rTbl), GprSlot(rOut), GprSlot(rAcc),
      GprSlot(rG),   GprSlot(rT),   static_cast<uint8_t>(RB(w5)), static_cast<uint8_t>(RB(w7)),
      0,             0,             0,             0,
      static_cast<uint8_t>(o0), static_cast<uint8_t>(o1),
      static_cast<uint8_t>(o2), static_cast<uint8_t>(o3),
  };
  std::memcpy(m1 + 8, &mask2, 4);
  op1 = Lowered{};
  std::memcpy(&op1.insn, m1, 16);

  uint8_t m2[16] = {};
  m2[0] = static_cast<uint8_t>(max_end);
  m2[1] = static_cast<uint8_t>(k0 | (k1 << 2) | (k2 << 4) | (k3 << 6));
  m2[2] = static_cast<uint8_t>(disp_wb);
  const int16_t disp_out = static_cast<int16_t>(Simm16(w11));
  const int16_t stride = static_cast<int16_t>(Simm16(w14));
  const uint32_t ops = static_cast<uint32_t>(c4 | (c6 << 4) | (c9 << 8) | (c10 << 12) |
                                             (c12 << 16) | ((upd ? 1u : 0u) << 20));
  std::memcpy(m2 + 4, &disp_out, 2);
  std::memcpy(m2 + 6, &stride, 2);
  std::memcpy(m2 + 8, &ops, 4);
  op2 = Lowered{};
  std::memcpy(&op2.insn, m2, 16);

  consumed = 16;
  return true;
}

/**
 * Matches a self-contained counted bdnz scalar-FP 6-element array update loop (25-26 insns ->
 * 4-record wide op) starting at words[i].
 */
bool TryFuseCountedFpLoop(const std::vector<uint32_t>& words, const std::vector<bool>& leader,
                          size_t i, uint32_t pc0, Lowered& out, Lowered& op1, Lowered& op2,
                          Lowered& op3, size_t& consumed) {
  const size_t n = words.size();
  if (i + 24 >= n)
    return false;
  const auto fp_kind = [](uint32_t w) -> int {
    if (RcBit(w))
      return -1;
    if (Op(w) == 59) {
      const uint32_t xo5 = (w >> 1) & 0x1F;
      return xo5 == 21 ? 0 : xo5 == 20 ? 1 : xo5 == 25 ? 2 : xo5 == 29 ? 3 : -1;
    }
    if (Op(w) == 63 && Xo10(w) == 40)
      return 4;
    return -1;
  };
  const auto pack_fp = [](uint32_t w) -> uint32_t {
    return RD(w) | (RA(w) << 8) | (RB(w) << 16) | (RC(w) << 24);
  };
  // w0..w5: 6 contiguous lfs off rP
  const uint32_t w0 = words[i];
  if (Op(w0) != 48 || RA(w0) == 0)
    return false;
  const uint32_t rP = RA(w0), f0 = RD(w0);
  const int32_t d_ld = Simm16(w0);
  if (f0 + 6 > 32 || d_ld < 0 || d_ld > 4000)
    return false;
  for (size_t k = 1; k < 6; ++k) {
    if (leader[i + k])
      return false;
    const uint32_t wk = words[i + k];
    if (Op(wk) != 48 || RA(wk) != rP || RD(wk) != f0 + k ||
        Simm16(wk) != d_ld + static_cast<int32_t>(k) * 4)
      return false;
  }
  // w6..w11: 6 single-precision FP arith ops
  int fk[6];
  for (size_t k = 0; k < 6; ++k) {
    if (leader[i + 6 + k])
      return false;
    fk[k] = fp_kind(words[i + 6 + k]);
    if (fk[k] < 0 || fk[k] > 3)
      return false;
  }
  // w12..w16/17: fcmpu/fcmpo ; bc +(16 or 20) ; cfp0..cfp2 ; [addi/li]
  if (leader[i + 12] || leader[i + 13] || leader[i + 14] || leader[i + 15] || leader[i + 16])
    return false;
  const uint32_t wc = words[i + 12], wb = words[i + 13];
  if (Op(wc) != 63 || (Xo10(wc) != 0 && Xo10(wc) != 32) || (wc & 1) || Op(wb) != 16 || (wb & 3) ||
      (RD(wb) & 0x14) != 0x04 || (RA(wb) >> 2) != (RD(wc) >> 2))
    return false;
  const int32_t bd = Simm16(wb & ~3u);
  const bool has_addi = (bd == 20) && (i + 25 < n) && !leader[i + 17] && Op(words[i + 17]) == 14;
  if (bd != 16 && !has_addi)
    return false;
  const size_t st_idx = has_addi ? 18 : 17;
  if (i + st_idx + 7 >= n)
    return false;
  if (has_addi && RD(words[i + 17]) == rP)
    return false;
  const int ck0 = fp_kind(words[i + 14]), ck1 = fp_kind(words[i + 15]),
            ck2 = fp_kind(words[i + 16]);
  if (ck0 < 0 || ck1 < 0 || ck2 < 0)
    return false;

  // st_idx..st_idx+5: 6 contiguous stfs of f0..f0+5 off rP
  // Note: st_idx IS the target of wb (so leader[i + st_idx] is expected to be true!).
  const uint32_t ws0 = words[i + st_idx];
  if (Op(ws0) != 52 || RA(ws0) != rP || RD(ws0) != f0)
    return false;
  const int32_t d_st = Simm16(ws0);
  if (d_st < 0 || d_st > 4000)
    return false;
  for (size_t k = 1; k < 6; ++k) {
    if (leader[i + st_idx + k])
      return false;
    const uint32_t wk = words[i + st_idx + k];
    if (Op(wk) != 52 || RA(wk) != rP || RD(wk) != f0 + k ||
        Simm16(wk) != d_st + static_cast<int32_t>(k) * 4)
      return false;
  }
  // st_idx+6: addi rP, rP, stride ; st_idx+7: bdnz pc0
  if (leader[i + st_idx + 6] || leader[i + st_idx + 7])
    return false;
  const uint32_t wa = words[i + st_idx + 6], wl = words[i + st_idx + 7];
  if (Op(wa) != 14 || RD(wa) != rP || RA(wa) != rP || Op(wl) != 16 || (wl & 3) ||
      (RD(wl) & 0x16) != 0x10)
    return false;
  if (pc0 + static_cast<uint32_t>(4 * (st_idx + 7)) + Simm16(wl & ~3u) != pc0)
    return false;
  // Make sure nothing OUTSIDE our internal branch wb targets st_idx!
  for (size_t k = 0; k < n; ++k) {
    if (k == i + 13)
      continue;
    uint32_t bt = 0;
    const uint32_t kpc = pc0 - static_cast<uint32_t>(4 * i) + static_cast<uint32_t>(4 * k);
    if (BranchTarget(words[k], kpc, bt) && bt == pc0 + static_cast<uint32_t>(4 * st_idx))
      return false;
  }

  HandlerFn fn = nullptr;
  if (fk[0] == 3 && fk[1] == 2 && fk[2] == 2 && fk[3] == 3 && fk[4] == 3 && fk[5] == 3 &&
      ck0 == 4 && ck1 == 2 && ck2 == 1) {
    fn = &CountedFpArrayLoop<Fp::kMadd, Fp::kMul, Fp::kMul, Fp::kMadd, Fp::kMadd, Fp::kMadd,
                             Fp::kNeg, Fp::kMul, Fp::kSub>;
  } else if (fk[0] == 3 && fk[1] == 3 && fk[2] == 3 && fk[3] == 3 && fk[4] == 3 && fk[5] == 3 &&
             ck0 == 4 && ck1 == 2 && ck2 == 1) {
    fn = &CountedFpArrayLoop<Fp::kMadd, Fp::kMadd, Fp::kMadd, Fp::kMadd, Fp::kMadd, Fp::kMadd,
                             Fp::kNeg, Fp::kMul, Fp::kSub>;
  } else if (fk[0] == 2 && fk[1] == 2 && fk[2] == 2 && fk[3] == 3 && fk[4] == 3 && fk[5] == 3 &&
             ck0 == 4 && ck1 == 2 && ck2 == 0) {
    fn = &CountedFpArrayLoop<Fp::kMul, Fp::kMul, Fp::kMul, Fp::kMadd, Fp::kMadd, Fp::kMadd,
                             Fp::kNeg, Fp::kMul, Fp::kAdd>;
  }
  if (!fn)
    return false;

  const uint32_t crf = RD(wc) >> 2, bit = RA(wb) & 3;
  const bool sense = (RD(wb) & 0x08) != 0;
  const uint32_t w_add = has_addi ? words[i + 17] : 0;
  const bool li = has_addi && RA(w_add) == 0;
  const uint32_t meta =
      crf | (bit << 3) | (sense ? 0x20u : 0u) | (has_addi ? 0x40u : 0u) | (li ? 0x80u : 0u);
  const uint32_t op_kinds = static_cast<uint32_t>(
      fk[0] | (fk[1] << 2) | (fk[2] << 4) | (fk[3] << 6) | (fk[4] << 8) | (fk[5] << 10) |
      (ck0 << 12) | (ck1 << 15) | (ck2 << 18));
  const uint32_t addi_word =
      has_addi ? (Uimm16(w_add) | ((li ? 0u : GprSlot(RA(w_add))) << 16) |
                  (GprSlot(RD(w_add)) << 24))
               : 0u;
  const uint16_t max_end = static_cast<uint16_t>(std::max(d_ld, d_st) + 24);
  const uint32_t stride_max = static_cast<uint32_t>(Uimm16(wa)) | (uint32_t{max_end} << 16);

  out = Lowered{};
  out.insn = Make(fn, f0, GprSlot(rP), RA(wc), RB(wc), Uimm16(w0) | (Uimm16(ws0) << 16));
  out.fwd_out = static_cast<int>(GprSlot(rP));
  out.ffwd_out = kFwdUnknown;

  const uint32_t p1[4] = {pack_fp(words[i + 6]), pack_fp(words[i + 7]), pack_fp(words[i + 8]),
                          pack_fp(words[i + 9])};
  const uint32_t p2[4] = {pack_fp(words[i + 10]), pack_fp(words[i + 11]), pack_fp(words[i + 14]),
                          pack_fp(words[i + 15])};
  const uint32_t p3[4] = {pack_fp(words[i + 16]), addi_word, meta | (op_kinds << 8), stride_max};
  op1 = Lowered{};
  op2 = Lowered{};
  op3 = Lowered{};
  std::memcpy(&op1.insn, p1, 16);
  std::memcpy(&op2.insn, p2, 16);
  std::memcpy(&op3.insn, p3, 16);
  consumed = st_idx + 8;
  return true;
}

/**
 * Matches multi-instruction (2..4 insn) wide superinstructions at words[i]:
 *   - 4-load struct read off one base (lwz/lhz/lbz) & 3/4-wide lwz/stw
 *   - RotateAlu2 (two consecutive rlwinm+xor/add/or/and into one reg)
 *   - AluRotateAlu (op1 ; rlwinm ; op2)
 *   - AluPairStore (op1 ; op2 ; stw/stwu)
 *   - RotateLwzxFast (precomputed mask rlwinm ; lwzx)
 * Returns true on match, writing wide record (out, op) and setting consumed.
 */
bool TryFuseWide(const std::vector<uint32_t>& words, const std::vector<bool>& leader, size_t i,
                 uint32_t pc0, Lowered& out, Lowered& op, size_t& consumed, int fwd) {
  const size_t n = words.size();
  const auto pair_op = [](uint32_t w, uint32_t& d, uint32_t& s1, uint32_t& s2) {
    if (Op(w) != 31 || RcBit(w) || (w & 0x400))
      return -1;
    const uint32_t xo = Xo10(w);
    const int k = xo == 266 ? 0 : xo == 235 ? 1 : xo == 28 ? 2 : xo == 444 ? 3 : xo == 316 ? 4 : -1;
    const bool logical = k >= 2;
    d = logical ? RA(w) : RD(w);
    s1 = logical ? RD(w) : RA(w);
    s2 = RB(w);
    return k;
  };
  const auto load_kind = [](uint32_t w) -> int {
    const uint32_t o = Op(w);
    return o == 34 ? 0 : o == 40 ? 1 : o == 32 ? 2 : -1;  // 0=lbz, 1=lhz, 2=lwz
  };

  const auto fp_arith_kind = [](uint32_t w) -> int {
    // 0=fadds, 1=fsubs, 2=fmuls, 3=fmadds, 4=fneg
    if (RcBit(w))
      return -1;
    if (Op(w) == 59) {
      const uint32_t xo5 = (w >> 1) & 0x1F;
      return xo5 == 21 ? 0 : xo5 == 20 ? 1 : xo5 == 25 ? 2 : xo5 == 29 ? 3 : -1;
    }
    if (Op(w) == 63 && Xo10(w) == 40)
      return 4;
    return -1;
  };
  const auto pack_fp_regs = [](uint32_t w) -> uint32_t {
    return RD(w) | (RA(w) << 8) | (RB(w) << 16) | (RC(w) << 24);
  };

  // 0. Contiguous N-wide stfs + addi rA,rA,step + bdnz target (N=6,4,3)
  {
    const uint32_t w0 = words[i];
    if (Op(w0) == 52 && RA(w0) != 0) {
      const uint32_t base_r = RA(w0), f0 = RD(w0);
      const int32_t d0 = Simm16(w0);
      size_t run = 1;
      while (run < 6 && i + run < n && !leader[i + run] && f0 + run < 32) {
        const uint32_t wk = words[i + run];
        if (Op(wk) != 52 || RA(wk) != base_r || RD(wk) != f0 + run ||
            Simm16(wk) != d0 + static_cast<int32_t>(run) * 4)
          break;
        ++run;
      }
      if ((run == 6 || run == 4 || run == 3) && i + run + 1 < n && !leader[i + run] &&
          !leader[i + run + 1]) {
        const uint32_t wa = words[i + run], wb = words[i + run + 1];
        if (Op(wa) == 14 && RD(wa) == base_r && RA(wa) == base_r && Op(wb) == 16 && !(wb & 3) &&
            (RD(wb) & 0x16) == 0x10) {
          out = Lowered{};
          out.insn = Make(run == 6   ? &FpBlockStoreBdnz<6>
                          : run == 4 ? &FpBlockStoreBdnz<4>
                                     : &FpBlockStoreBdnz<3>,
                          f0, GprSlot(base_r), static_cast<uint32_t>(run), 0,
                          Uimm16(w0) | (Uimm16(wa) << 16));
          out.fwd_out = static_cast<int>(GprSlot(base_r));
          out.ffwd_out = kFwdKeep;
          op = Lowered{};
          op.insn = Make(&Fault);
          op.has_target = true;
          op.target = pc0 + static_cast<uint32_t>(4 * (run + 1)) + Simm16(wb & ~3u);
          consumed = run + 2;
          return true;
        }
      }
    }
  }

  // 0a. 6 consecutive single-precision FP ops in one 2-record wide op (e.g. 2x 3D vector updates)
  if (i + 5 < n && !leader[i + 1] && !leader[i + 2] && !leader[i + 3] && !leader[i + 4] &&
      !leader[i + 5]) {
    const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2], w3 = words[i + 3],
                   w4 = words[i + 4], w5 = words[i + 5];
    const int f0 = fp_arith_kind(w0), f1 = fp_arith_kind(w1), f2 = fp_arith_kind(w2),
              f3 = fp_arith_kind(w3), f4 = fp_arith_kind(w4), f5 = fp_arith_kind(w5);
    HandlerFn fn = nullptr;
    if (f0 == 3 && f1 == 2 && f2 == 2 && f3 == 3 && f4 == 3 && f5 == 3)
      fn = &FpArith6<Fp::kMadd, Fp::kMul, Fp::kMul, Fp::kMadd, Fp::kMadd, Fp::kMadd>;
    else if (f0 == 3 && f1 == 3 && f2 == 3 && f3 == 3 && f4 == 3 && f5 == 3)
      fn = &FpArith6<Fp::kMadd, Fp::kMadd, Fp::kMadd, Fp::kMadd, Fp::kMadd, Fp::kMadd>;
    else if (f0 == 2 && f1 == 2 && f2 == 2 && f3 == 3 && f4 == 3 && f5 == 3)
      fn = &FpArith6<Fp::kMul, Fp::kMul, Fp::kMul, Fp::kMadd, Fp::kMadd, Fp::kMadd>;
    else if (f0 == 0 && f1 == 0 && f2 == 0 && f3 == 3 && f4 == 3 && f5 == 3)
      fn = &FpArith6<Fp::kAdd, Fp::kAdd, Fp::kAdd, Fp::kMadd, Fp::kMadd, Fp::kMadd>;
    else if (f0 == 2 && f1 == 2 && f2 == 2 && f3 == 0 && f4 == 0 && f5 == 0)
      fn = &FpArith6<Fp::kMul, Fp::kMul, Fp::kMul, Fp::kAdd, Fp::kAdd, Fp::kAdd>;
    else if (f0 == 0 && f1 == 0 && f2 == 0 && f3 == 0 && f4 == 0 && f5 == 0)
      fn = &FpArith6<Fp::kAdd, Fp::kAdd, Fp::kAdd, Fp::kAdd, Fp::kAdd, Fp::kAdd>;
    if (fn) {
      out = Lowered{};
      out.insn = Make(fn, RD(w0), RA(w0), RB(w0), RC(w0), pack_fp_regs(w1));
      out.fwd_out = kFwdKeep;
      out.ffwd_out = static_cast<int>(RD(w5));
      op = Lowered{};
      const uint32_t p[4] = {pack_fp_regs(w2), pack_fp_regs(w3), pack_fp_regs(w4),
                             pack_fp_regs(w5)};
      std::memcpy(&op.insn, p, sizeof(p));
      consumed = 6;
      return true;
    }
  }

  // 0a2. Branchless FP if-conversion: fcmpu/fcmpo crF ; bc crF, +(16 or 20) ; fp0..fp2 ; [addi/li]
  if (i + 4 < n && !leader[i + 1] && !leader[i + 2] && !leader[i + 3] && !leader[i + 4]) {
    const uint32_t w0 = words[i], w1 = words[i + 1];
    if (Op(w0) == 63 && (Xo10(w0) == 0 || Xo10(w0) == 32) && !(w0 & 1) && Op(w1) == 16 &&
        !(w1 & 3) && (RD(w1) & 0x14) == 0x04 && (RA(w1) >> 2) == (RD(w0) >> 2)) {
      const int32_t bd = Simm16(w1 & ~3u);
      const bool has_addi = (bd == 20) && (i + 5 < n) && !leader[i + 5] && Op(words[i + 5]) == 14;
      if (bd == 16 || has_addi) {
        const uint32_t w2 = words[i + 2], w3 = words[i + 3], w4 = words[i + 4];
        const int f0 = fp_arith_kind(w2), f1 = fp_arith_kind(w3), f2 = fp_arith_kind(w4);
        HandlerFn fn = nullptr;
        if (f0 == 4 && f1 == 2 && f2 == 1)
          fn = &FcmpSkipFp3Addi<Fp::kNeg, Fp::kMul, Fp::kSub>;
        else if (f0 == 4 && f1 == 2 && f2 == 0)
          fn = &FcmpSkipFp3Addi<Fp::kNeg, Fp::kMul, Fp::kAdd>;
        else if (f0 == 2 && f1 == 1 && f2 == 0)
          fn = &FcmpSkipFp3Addi<Fp::kMul, Fp::kSub, Fp::kAdd>;
        else if (f0 == 0 && f1 == 2 && f2 == 1)
          fn = &FcmpSkipFp3Addi<Fp::kAdd, Fp::kMul, Fp::kSub>;
        else if (f0 == 1 && f1 == 2 && f2 == 0)
          fn = &FcmpSkipFp3Addi<Fp::kSub, Fp::kMul, Fp::kAdd>;
        else if (f0 == 3 && f1 == 3 && f2 == 3)
          fn = &FcmpSkipFp3Addi<Fp::kMadd, Fp::kMadd, Fp::kMadd>;
        if (fn) {
          const uint32_t crf = RD(w0) >> 2, bit = RA(w1) & 3;
          const bool sense = (RD(w1) & 0x08) != 0;
          const uint32_t w5 = has_addi ? words[i + 5] : 0;
          const bool li = has_addi && RA(w5) == 0;
          const uint32_t meta = crf | (bit << 3) | (sense ? 0x20u : 0u) |
                                (has_addi ? 0x40u : 0u) | (li ? 0x80u : 0u);
          out = Lowered{};
          out.insn = Make(fn, meta, RA(w0), RB(w0), has_addi ? GprSlot(RD(w5)) : 0u,
                          pack_fp_regs(w2));
          out.fwd_out = has_addi ? kFwdUnknown : kFwdKeep;
          out.ffwd_out = kFwdUnknown;
          op = Lowered{};
          const uint32_t p[4] = {
              pack_fp_regs(w3),
              pack_fp_regs(w4),
              has_addi ? (Uimm16(w5) | ((li ? 0u : GprSlot(RA(w5))) << 16)) : 0u,
              0u,
          };
          std::memcpy(&op.insn, p, sizeof(p));
          consumed = has_addi ? 6 : 5;
          return true;
        }
      }
    }
  }

  // 0a3. StructLoad4Mix: 4-load struct read off rP + op1 d0,d0,d1 ; rlwinm d0,d0,sh ; op2 d0,d0,d2
  if (i + 6 < n && !leader[i + 1] && !leader[i + 2] && !leader[i + 3] && !leader[i + 4] &&
      !leader[i + 5] && !leader[i + 6]) {
    const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2], w3 = words[i + 3],
                   w4 = words[i + 4], w5 = words[i + 5], w6 = words[i + 6];
    const int k0 = load_kind(w0), k1 = load_kind(w1), k2 = load_kind(w2), k3 = load_kind(w3);
    const uint32_t base_r = RA(w0);
    const int32_t o0 = Simm16(w0), o1 = Simm16(w1), o2 = Simm16(w2), o3 = Simm16(w3);
    if (k0 == 2 && k1 == 2 && base_r != 0 && RA(w1) == base_r && RA(w2) == base_r &&
        RA(w3) == base_r && ((k2 == 2 && k3 == 2) || (k2 == 1 && (k3 == 0 || k3 == 1))) &&
        o0 >= 0 && o0 <= 240 && o1 >= 0 && o1 <= 240 && o2 >= 0 && o2 <= 240 && o3 >= 0 &&
        o3 <= 240) {
      const uint32_t d0 = RD(w0), d1 = RD(w1), d2 = RD(w2), d3 = RD(w3);
      const bool distinct = d0 != base_r && d1 != base_r && d2 != base_r && d3 != base_r &&
                            d0 != d1 && d0 != d2 && d0 != d3 && d1 != d2 && d1 != d3 && d2 != d3;
      uint32_t md4, ma4, mb4, md6, ma6, mb6;
      const int c4 = pair_op(w4, md4, ma4, mb4);
      const int c6 = pair_op(w6, md6, ma6, mb6);
      if (distinct && (c4 == 0 || c4 == 4) && md4 == d0 &&
          ((ma4 == d0 && mb4 == d1) || (mb4 == d0 && ma4 == d1)) && Op(w5) == 21 && !RcBit(w5) &&
          RC(w5) <= ((w5 >> 1) & 0x1F) && RD(w5) == d0 && RA(w5) == d0 &&
          (c6 == 0 || c6 == 2 || c6 == 3 || c6 == 4) && md6 == d0 &&
          ((ma6 == d0 && mb6 == d2) || (mb6 == d0 && ma6 == d2))) {
        const uint32_t mask = static_cast<uint32_t>(MaskBits32(RC(w5), (w5 >> 1) & 0x1F));
        const uint32_t end0 = static_cast<uint32_t>(o0) + 4u;
        const uint32_t end1 = static_cast<uint32_t>(o1) + 4u;
        const uint32_t end2 = static_cast<uint32_t>(o2) + (k2 == 2 ? 4u : 2u);
        const uint32_t end3 = static_cast<uint32_t>(o3) + (k3 == 2 ? 4u : k3 == 1 ? 2u : 1u);
        const uint32_t max_end = std::max(std::max(end0, end1), std::max(end2, end3));
        out = Lowered{};
        out.insn = Make(nullptr, GprSlot(d0), GprSlot(base_r), GprSlot(d1), GprSlot(d2), mask);
        const auto pick = [&](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          const int i4 = c4 == 0 ? 0 : 1;
          const int i6 = c6 == 0 ? 0 : c6 == 2 ? 1 : c6 == 3 ? 2 : 3;
          auto for_types = [&](auto t2, auto t3) -> HandlerFn {
            using T2 = decltype(t2);
            using T3 = decltype(t3);
            static constexpr HandlerFn kT[2][4] = {
                {&StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kAdd, Alu::kAdd, V>,
                 &StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kAdd, Alu::kAnd, V>,
                 &StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kAdd, Alu::kOr, V>,
                 &StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kAdd, Alu::kXor, V>},
                {&StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kXor, Alu::kAdd, V>,
                 &StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kXor, Alu::kAnd, V>,
                 &StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kXor, Alu::kOr, V>,
                 &StructLoad4Mix<uint32_t, uint32_t, T2, T3, Alu::kXor, Alu::kXor, V>}};
            return kT[i4][i6];
          };
          if (k2 == 2)
            return for_types(uint32_t{}, uint32_t{});
          if (k3 == 0)
            return for_types(uint16_t{}, uint8_t{});
          return for_types(uint16_t{}, uint16_t{});
        };
        out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, pick);
        out.fwd_out = static_cast<int>(GprSlot(d0));
        out.ffwd_out = kFwdKeep;
        op = Lowered{};
        const uint8_t widths = static_cast<uint8_t>(k0 | (k1 << 2) | (k2 << 4) | (k3 << 6));
        const uint8_t meta[8] = {
            GprSlot(d3),
            static_cast<uint8_t>(RB(w5)),
            static_cast<uint8_t>(max_end),
            widths,
            static_cast<uint8_t>(o0),
            static_cast<uint8_t>(o1),
            static_cast<uint8_t>(o2),
            static_cast<uint8_t>(o3),
        };
        std::memset(&op.insn, 0, sizeof(op.insn));
        std::memcpy(&op.insn, meta, sizeof(meta));
        consumed = 7;
        return true;
      }
    }
  }

  // 0a4. GatherAluStore: rlwinm rT,rD,sh,mask ; lwzx rG,rTbl,rT ; op1 rD,rD,rG ; op2 rD,rD,rC ;
  //      stw/stwu rD, disp16(rOut)
  if (i + 4 < n && !leader[i + 1] && !leader[i + 2] && !leader[i + 3] && !leader[i + 4]) {
    const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2], w3 = words[i + 3],
                   w4 = words[i + 4];
    if (Op(w0) == 21 && !RcBit(w0) && RC(w0) <= ((w0 >> 1) & 0x1F) && Op(w1) == 31 && !RcBit(w1) &&
        !(w1 & 0x400) && Xo10(w1) == 23 && RA(w1) != 0 && (Op(w4) == 36 || Op(w4) == 37) &&
        RA(w4) != 0) {
      const uint32_t rT = RA(w0), rS = RD(w0), rG = RD(w1);
      const uint32_t s1 = RA(w1), s2 = RB(w1);
      if (s1 == rT || s2 == rT) {
        const uint32_t rTbl = s2 == rT ? s1 : s2;
        uint32_t d2, a2, b2, d3, a3, b3;
        const int c2 = pair_op(w2, d2, a2, b2);
        const int c3 = pair_op(w3, d3, a3, b3);
        const uint32_t rOut = RA(w4);
        if ((c2 == 0 || c2 == 4) && (c3 == 0 || c3 == 1 || c3 == 4) && d2 == rS && d3 == rS &&
            RD(w4) == rS && rTbl != rT && rTbl != rS && rG != rS && rT != rS && rOut != rS &&
            rOut != rT && rOut != rG && ((a2 == rS && b2 == rG) || (b2 == rS && a2 == rG)) &&
            ((a3 == rS) != (b3 == rS))) {
          const uint32_t rC = a3 == rS ? b3 : a3;
          if (rC != rS && rC != rT && rC != rG) {
            const uint32_t mask = static_cast<uint32_t>(MaskBits32(RC(w0), (w0 >> 1) & 0x1F));
            const bool upd = Op(w4) == 37;
            const int i2 = c2 == 0 ? 0 : 1;
            const int i3 = c3 == 0 ? 0 : c3 == 1 ? 1 : 2;
            out = Lowered{};
            out.insn = Make(nullptr, GprSlot(rS), GprSlot(rTbl), GprSlot(rC), GprSlot(rOut), mask);
            out.insn.fn = PickFwd<kFwRd>(fwd, out.insn, [&](auto W) -> HandlerFn {
              constexpr unsigned V = W.value;
              static constexpr HandlerFn kT[2][2][3] = {
                  {{&GatherAluStore<Alu::kAdd, Alu::kAdd, false, V>,
                    &GatherAluStore<Alu::kAdd, Alu::kMullw, false, V>,
                    &GatherAluStore<Alu::kAdd, Alu::kXor, false, V>},
                   {&GatherAluStore<Alu::kXor, Alu::kAdd, false, V>,
                    &GatherAluStore<Alu::kXor, Alu::kMullw, false, V>,
                    &GatherAluStore<Alu::kXor, Alu::kXor, false, V>}},
                  {{&GatherAluStore<Alu::kAdd, Alu::kAdd, true, V>,
                    &GatherAluStore<Alu::kAdd, Alu::kMullw, true, V>,
                    &GatherAluStore<Alu::kAdd, Alu::kXor, true, V>},
                   {&GatherAluStore<Alu::kXor, Alu::kAdd, true, V>,
                    &GatherAluStore<Alu::kXor, Alu::kMullw, true, V>,
                    &GatherAluStore<Alu::kXor, Alu::kXor, true, V>}}};
              return kT[upd][i2][i3];
            });
            out.fwd_out = static_cast<int>(GprSlot(rS));
            out.ffwd_out = kFwdKeep;
            op = Lowered{};
            uint8_t meta[8] = {GprSlot(rG), GprSlot(rT), static_cast<uint8_t>(RB(w0)), 0, 0, 0, 0,
                               0};
            const int16_t disp16 = static_cast<int16_t>(Simm16(w4));
            std::memcpy(meta + 4, &disp16, 2);
            std::memset(&op.insn, 0, sizeof(op.insn));
            std::memcpy(&op.insn, meta, sizeof(meta));
            consumed = 5;
            return true;
          }
        }
      }
    }
  }

  // 0b. 3 consecutive single-precision FP ops: (fmadds,fmadds,fmadds), (fmadds,fmuls,fmuls),
  //     (fmuls,fmuls,fmuls), (fmuls,fmuls,fmadds), (fneg,fmuls,fsubs), (fadds,fadds,fadds)
  if (i + 2 < n && !leader[i + 1] && !leader[i + 2]) {
    const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2];
    const int f0 = fp_arith_kind(w0), f1 = fp_arith_kind(w1), f2 = fp_arith_kind(w2);
    HandlerFn fn = nullptr;
    if (f0 == 3 && f1 == 3 && f2 == 3)
      fn = &FpTripleArith<Fp::kMadd, Fp::kMadd, Fp::kMadd>;
    else if (f0 == 3 && f1 == 2 && f2 == 2)
      fn = &FpTripleArith<Fp::kMadd, Fp::kMul, Fp::kMul>;
    else if (f0 == 2 && f1 == 2 && f2 == 2)
      fn = &FpTripleArith<Fp::kMul, Fp::kMul, Fp::kMul>;
    else if (f0 == 2 && f1 == 2 && f2 == 3)
      fn = &FpTripleArith<Fp::kMul, Fp::kMul, Fp::kMadd>;
    else if (f0 == 4 && f1 == 2 && f2 == 1)
      fn = &FpTripleArith<Fp::kNeg, Fp::kMul, Fp::kSub>;
    else if (f0 == 0 && f1 == 0 && f2 == 0)
      fn = &FpTripleArith<Fp::kAdd, Fp::kAdd, Fp::kAdd>;
    if (fn) {
      out = Lowered{};
      out.insn = Make(fn, RD(w0), RA(w0), RB(w0), RC(w0), pack_fp_regs(w1));
      out.fwd_out = kFwdKeep;
      out.ffwd_out = static_cast<int>(RD(w2));
      op = Lowered{};
      op.insn = Make(&Fault, RD(w2), RA(w2), RB(w2), RC(w2), 0);
      consumed = 3;
      return true;
    }
  }

  // 1. 4-load struct read off one base: (lwz,lwz,lwz,lwz), (lwz,lwz,lhz,lbz), (lwz,lwz,lhz,lhz)
  if (i + 3 < n && !leader[i + 1] && !leader[i + 2] && !leader[i + 3]) {
    const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2], w3 = words[i + 3];
    // 1z0. RotateAluSrawiAlu: rlwinm rT1,rS,sh1,mask ; op1 rD,rX,rT1 ; srawi rT2,rD,sh2 ;
    //      op2 rD,rD,rT2
    if (Op(w0) == 21 && !RcBit(w0) && RC(w0) <= ((w0 >> 1) & 0x1F) && Op(w2) == 31 &&
        Xo10(w2) == 824 && !RcBit(w2)) {
      uint32_t d1, a1, b1, d3, a3, b3;
      const int c1 = pair_op(w1, d1, a1, b1), c3 = pair_op(w3, d3, a3, b3);
      const uint32_t t1 = RA(w0), s1 = RD(w0), t2 = RA(w2);
      if ((c1 == 0 || c1 == 4) && (c3 == 0 || c3 == 4) && RD(w2) == d1 && d3 == d1 &&
          (a1 == t1 || b1 == t1) && ((a3 == d1 && b3 == t2) || (b3 == d1 && a3 == t2))) {
        const uint32_t rx = b1 == t1 ? a1 : b1;
        if (t1 != rx && t1 != d1 && t2 != d1) {
          const uint32_t mask1 = static_cast<uint32_t>(MaskBits32(RC(w0), (w0 >> 1) & 0x1F));
          const uint32_t sh2 = RB(w2);
          const uint32_t ca_mask2 = sh2 ? (0xFFFFFFFFu >> (32 - sh2)) : 0u;
          out = Lowered{};
          out.insn = Make(nullptr, GprSlot(d1), GprSlot(s1), GprSlot(rx), RB(w0), mask1);
          const int i1 = c1 == 0 ? 0 : 1;
          const int i3 = c3 == 0 ? 0 : 1;
          out.insn.fn = PickFwd<kFwRa, kFwRb>(fwd, out.insn, [i1, i3](auto W) -> HandlerFn {
            constexpr unsigned V = W.value;
            static constexpr HandlerFn kT[2][2] = {
                {&RotateAluSrawiAlu<Alu::kAdd, Alu::kAdd, V>,
                 &RotateAluSrawiAlu<Alu::kAdd, Alu::kXor, V>},
                {&RotateAluSrawiAlu<Alu::kXor, Alu::kAdd, V>,
                 &RotateAluSrawiAlu<Alu::kXor, Alu::kXor, V>}};
            return kT[i1][i3];
          });
          out.fwd_out = static_cast<int>(GprSlot(d1));
          out.ffwd_out = kFwdKeep;
          op = Lowered{};
          op.insn = Make(&Fault, GprSlot(t1), GprSlot(t2), sh2, 0, ca_mask2);
          consumed = 4;
          return true;
        }
      }
    }
    // 1z1. CmpSkipAddiAlu: cmp(l)w(i) crF ; bc crF,+12 ; addi/li rD1 ; add/and/or/xor rD2,rX,rY
    {
      const bool cmp_imm = Op(w0) == 10 || Op(w0) == 11;
      const bool cmp_reg = Op(w0) == 31 && (Xo10(w0) == 0 || Xo10(w0) == 32) && !(w0 & 1);
      if ((cmp_imm || cmp_reg) && !((w0 >> 21) & 1) && Op(w1) == 16 && !(w1 & 3) &&
          (RD(w1) & 0x14) == 0x04 && Simm16(w1 & ~3u) == 12 && Op(w2) == 14) {
        const uint32_t crf = RD(w0) >> 2, bi = RA(w1);
        const unsigned bit = bi & 3;
        uint32_t d2, s1, s2;
        const int c3 = pair_op(w3, d2, s1, s2);
        if (bi >> 2 == crf && bit < 3 && (c3 == 0 || c3 == 2 || c3 == 3 || c3 == 4)) {
          const bool sense = (RD(w1) & 0x08) != 0;
          const bool li = RA(w2) == 0;
          const bool is_signed = cmp_imm ? Op(w0) == 11 : Xo10(w0) == 0;
          const uint32_t imm =
              Uimm16(w2) | (GprSlot(RD(w2)) << 16) | (li ? 0u : (GprSlot(RA(w2)) << 24));
          out = Lowered{};
          out.insn = cmp_imm ? MakePacked(nullptr, crf, GprSlot(RA(w0)), Uimm16(w0), imm)
                             : Make(nullptr, crf, GprSlot(RA(w0)), GprSlot(RB(w0)), 0, imm);
          const auto make = [&](auto W) -> HandlerFn {
            constexpr unsigned V = W.value;
            const int oi = c3 == 0 ? 0 : c3 == 2 ? 1 : c3 == 3 ? 2 : 3;
            static constexpr HandlerFn kT[2][2][4] = {
                {{&CmpSkipAddiAlu<uint32_t, false, Alu::kAdd, V>,
                  &CmpSkipAddiAlu<uint32_t, false, Alu::kAnd, V>,
                  &CmpSkipAddiAlu<uint32_t, false, Alu::kOr, V>,
                  &CmpSkipAddiAlu<uint32_t, false, Alu::kXor, V>},
                 {&CmpSkipAddiAlu<uint32_t, true, Alu::kAdd, V>,
                  &CmpSkipAddiAlu<uint32_t, true, Alu::kAnd, V>,
                  &CmpSkipAddiAlu<uint32_t, true, Alu::kOr, V>,
                  &CmpSkipAddiAlu<uint32_t, true, Alu::kXor, V>}},
                {{&CmpSkipAddiAlu<int32_t, false, Alu::kAdd, V>,
                  &CmpSkipAddiAlu<int32_t, false, Alu::kAnd, V>,
                  &CmpSkipAddiAlu<int32_t, false, Alu::kOr, V>,
                  &CmpSkipAddiAlu<int32_t, false, Alu::kXor, V>},
                 {&CmpSkipAddiAlu<int32_t, true, Alu::kAdd, V>,
                  &CmpSkipAddiAlu<int32_t, true, Alu::kAnd, V>,
                  &CmpSkipAddiAlu<int32_t, true, Alu::kOr, V>,
                  &CmpSkipAddiAlu<int32_t, true, Alu::kXor, V>}}};
            return kT[is_signed][cmp_imm][oi];
          };
          out.insn.fn = cmp_imm ? PickFwd<kFwRa>(fwd, out.insn, make)
                                : PickFwd<kFwRa, kFwRb>(fwd, out.insn, make);
          out.fwd_out = static_cast<int>(GprSlot(d2));
          out.ffwd_out = kFwdKeep;
          op = Lowered{};
          const uint32_t flags = (bit * 8u) | (sense ? 0x20u : 0u) | (li ? 0x40u : 0u);
          op.insn = Make(&Fault, GprSlot(d2), GprSlot(s1), GprSlot(s2), flags, 0);
          consumed = 4;
          return true;
        }
      }
    }
    // 1z2. MrAddiCmpBranch: mr rM,rS ; addi rD,rA,simm ; cmp(l)wi crF,rD,imm ; bc crF, target
    if (Op(w0) == 31 && Xo10(w0) == 444 && !RcBit(w0) && RD(w0) == RB(w0) && Op(w1) == 14 &&
        RA(w1) != 0 && (Op(w2) == 10 || Op(w2) == 11) && !((w2 >> 21) & 1) && RA(w2) == RD(w1) &&
        Op(w3) == 16 && !(w3 & 3) && (RD(w3) & 0x14) == 0x04) {
      const uint32_t crf = RD(w2) >> 2, bi = RA(w3);
      const unsigned bit = bi & 3;
      if (bi >> 2 == crf && bit < 3) {
        const bool sense = (RD(w3) & 0x08) != 0, is_signed = Op(w2) == 11;
        out = Lowered{};
        out.insn = Make(nullptr, GprSlot(RD(w1)), GprSlot(RA(w1)), crf, GprSlot(RD(w0)),
                        Uimm16(w1) | (Uimm16(w2) << 16));
        out.insn.fn = PickFwd<kFwRc>(fwd, out.insn, [is_signed](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          return is_signed ? &MrAddiCmpBranch<true, V> : &MrAddiCmpBranch<false, V>;
        });
        out.fwd_out = static_cast<int>(GprSlot(RD(w1)));
        out.ffwd_out = kFwdKeep;
        op = Lowered{};
        const uint32_t flags = (bit * 8u) | (sense ? 0x20u : 0u);
        op.insn = Make(&Fault, GprSlot(RA(w0)), flags, 0, 0, 0);
        op.has_target = true;
        op.target = pc0 + 12 + Simm16(w3 & ~3u);
        consumed = 4;
        return true;
      }
    }
    // 1a. AluStoreStepBdnz: op rD,rA,rB ; stw rD,d(rP) ; addi rP,rP,step ; bdnz target
    uint32_t d0, a0, b0;
    const int c0 = pair_op(w0, d0, a0, b0);
    if ((c0 == 0 || c0 == 1 || c0 == 2 || c0 == 3 || c0 == 4) && Op(w1) == 36 && RD(w1) == d0 &&
        RA(w1) != 0 && RA(w1) != d0 && Op(w2) == 14 && RD(w2) == RA(w1) && RA(w2) == RA(w1) &&
        Op(w3) == 16 && !(w3 & 3) && (RD(w3) & 0x16) == 0x10) {
      out = Lowered{};
      out.insn = Make(nullptr, GprSlot(d0), GprSlot(a0), GprSlot(b0), GprSlot(RA(w1)),
                      Uimm16(w1) | (Uimm16(w2) << 16));
      out.insn.fn = PickFwd<kFwRa, kFwRb>(fwd, out.insn, [c0](auto W) -> HandlerFn {
        constexpr unsigned V = W.value;
        static constexpr HandlerFn kT[5] = {
            &AluStoreStepBdnz<Alu::kAdd, V>, &AluStoreStepBdnz<Alu::kMullw, V>,
            &AluStoreStepBdnz<Alu::kAnd, V>, &AluStoreStepBdnz<Alu::kOr, V>,
            &AluStoreStepBdnz<Alu::kXor, V>};
        return kT[c0];
      });
      out.fwd_out = static_cast<int>(GprSlot(RA(w1)));
      out.ffwd_out = kFwdKeep;
      op = Lowered{};
      op.insn = Make(&Fault);
      op.has_target = true;
      op.target = pc0 + 12 + Simm16(w3 & ~3u);
      consumed = 4;
      return true;
    }
    const int k0 = load_kind(w0), k1 = load_kind(w1), k2 = load_kind(w2), k3 = load_kind(w3);
    const uint32_t base_r = RA(w0);
    if (k0 == 2 && k1 == 2 && base_r != 0 && RA(w1) == base_r && RA(w2) == base_r &&
        RA(w3) == base_r && RD(w0) != base_r && RD(w1) != base_r && RD(w2) != base_r &&
        ((k2 == 2 && k3 == 2) || (k2 == 1 && (k3 == 0 || k3 == 1)))) {
      out = Lowered{};
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(base_r), GprSlot(RD(w1)), GprSlot(RD(w2)),
                      Uimm16(w0) | (Uimm16(w1) << 16));
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
        constexpr unsigned V = W.value;
        if (k2 == 2)
          return &StructLoad4<uint32_t, uint32_t, uint32_t, uint32_t, V>;
        if (k3 == 0)
          return &StructLoad4<uint32_t, uint32_t, uint16_t, uint8_t, V>;
        return &StructLoad4<uint32_t, uint32_t, uint16_t, uint16_t, V>;
      });
      out.fwd_out = static_cast<int>(GprSlot(RD(w3)));
      out.ffwd_out = kFwdKeep;
      const uint32_t widths =
          static_cast<uint32_t>(k0 | (k1 << 2) | (k2 << 4) | (k3 << 6));
      op = Lowered{};
      op.insn = Make(&Fault, GprSlot(RD(w3)), widths, 0, 0, Uimm16(w2) | (Uimm16(w3) << 16));
      consumed = 4;
      return true;
    }
    // 1b. 4 consecutive stw off one base
    if (Op(w0) == 36 && Op(w1) == 36 && Op(w2) == 36 && Op(w3) == 36 && base_r != 0 &&
        RA(w1) == base_r && RA(w2) == base_r && RA(w3) == base_r) {
      out = Lowered{};
      out.insn = Make(&WordStoreMulti<true>, GprSlot(RD(w0)), GprSlot(base_r), GprSlot(RD(w1)),
                      GprSlot(RD(w2)), Uimm16(w0) | (Uimm16(w1) << 16));
      out.fwd_out = kFwdKeep;
      out.ffwd_out = kFwdKeep;
      op = Lowered{};
      op.insn = Make(&Fault, GprSlot(RD(w3)), 0, 0, 0, Uimm16(w2) | (Uimm16(w3) << 16));
      consumed = 4;
      return true;
    }
    // 2. RotateAlu2: rlwinm rT,rD,sh0 ; op rD,rD,rT ; rlwinm rT,rD,sh1 ; op rD,rD,rT
    if (Op(w0) == 21 && !RcBit(w0) && RC(w0) <= ((w0 >> 1) & 0x1F) && Op(w2) == 21 &&
        !RcBit(w2) && RC(w2) <= ((w2 >> 1) & 0x1F)) {
      uint32_t d1, a1, b1, d3, a3, b3;
      const int c1 = pair_op(w1, d1, a1, b1), c3 = pair_op(w3, d3, a3, b3);
      const uint32_t t0 = RA(w0), s0 = RD(w0), t1 = RA(w2), s1 = RD(w2);
      if (c1 >= 0 && c1 != 1 && c1 == c3 && t0 == t1 && s0 == d1 && s1 == d1 && d3 == d1 &&
          d1 != t0 && ((a1 == d1 && b1 == t0) || (b1 == d1 && a1 == t0)) &&
          ((a3 == d1 && b3 == t1) || (b3 == d1 && a3 == t1))) {
        const uint32_t m0 = static_cast<uint32_t>(MaskBits32(RC(w0), (w0 >> 1) & 0x1F));
        const uint32_t m1 = static_cast<uint32_t>(MaskBits32(RC(w2), (w2 >> 1) & 0x1F));
        out = Lowered{};
        out.insn = Make(nullptr, GprSlot(d1), GprSlot(t0), RB(w0), RB(w2), m0);
        out.insn.fn = PickFwd<kFwRd>(fwd, out.insn, [c1](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          if (c1 == 0)
            return &RotateAlu2<Alu::kAdd, V>;
          if (c1 == 2)
            return &RotateAlu2<Alu::kAnd, V>;
          if (c1 == 3)
            return &RotateAlu2<Alu::kOr, V>;
          return &RotateAlu2<Alu::kXor, V>;
        });
        out.fwd_out = static_cast<int>(GprSlot(d1));
        out.ffwd_out = kFwdKeep;
        op = Lowered{};
        op.insn = Make(&Fault, 0, 0, 0, 0, m1);
        consumed = 4;
        return true;
      }
    }
  }

  // 3. 3-wide lwz/stw off one base
  if (i + 2 < n && !leader[i + 1] && !leader[i + 2]) {
    const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2];
    const uint32_t base_r = RA(w0);
    if (Op(w0) == 32 && Op(w1) == 32 && Op(w2) == 32 && base_r != 0 && RA(w1) == base_r &&
        RA(w2) == base_r && RD(w0) != base_r && RD(w1) != base_r) {
      out = Lowered{};
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(base_r), GprSlot(RD(w1)), GprSlot(RD(w2)),
                      Uimm16(w0) | (Uimm16(w1) << 16));
      out.insn.fn = PickFwd<kFwRa>(
          fwd, out.insn, [](auto W) -> HandlerFn { return &WordLoadTriple<W.value>; });
      out.fwd_out = static_cast<int>(GprSlot(RD(w2)));
      out.ffwd_out = kFwdKeep;
      op = Lowered{};
      op.insn = Make(&Fault, 0, 0, 0, 0, Uimm16(w2));
      consumed = 3;
      return true;
    }
    if (Op(w0) == 36 && Op(w1) == 36 && Op(w2) == 36 && base_r != 0 && RA(w1) == base_r &&
        RA(w2) == base_r) {
      out = Lowered{};
      out.insn = Make(&WordStoreMulti<false>, GprSlot(RD(w0)), GprSlot(base_r), GprSlot(RD(w1)),
                      GprSlot(RD(w2)), Uimm16(w0) | (Uimm16(w1) << 16));
      out.fwd_out = kFwdKeep;
      out.ffwd_out = kFwdKeep;
      op = Lowered{};
      op.insn = Make(&Fault, 0, 0, 0, 0, Uimm16(w2));
      consumed = 3;
      return true;
    }
    // 4. AluRotateAlu: op1 rX, rA, rB ; rlwinm rT, rX, sh, mb, me ; op2 rD, rY, rT
    uint32_t d0, a0, b0, d2, a2, b2;
    const int c0 = pair_op(w0, d0, a0, b0);
    if ((c0 == 0 || c0 == 4) && Op(w1) == 21 && !RcBit(w1) && RC(w1) <= ((w1 >> 1) & 0x1F) &&
        RD(w1) == d0) {
      const uint32_t rt = RA(w1);
      const int c2 = pair_op(w2, d2, a2, b2);
      if ((c2 == 0 || c2 == 2 || c2 == 3 || c2 == 4) && (a2 == rt || b2 == rt)) {
        const uint32_t ry = b2 == rt ? a2 : b2;
        const bool in_place = (d0 == rt && rt == d2 && ry != d2);
        const uint32_t mask = static_cast<uint32_t>(MaskBits32(RC(w1), (w1 >> 1) & 0x1F));
        out = Lowered{};
        out.insn = Make(nullptr, GprSlot(d2), GprSlot(a0), GprSlot(b0), GprSlot(ry), mask);
        const auto pick = [&](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          const int i0 = c0 == 0 ? 0 : 1;
          const int i2 = c2 == 0 ? 0 : c2 == 2 ? 1 : c2 == 3 ? 2 : 3;
          static constexpr HandlerFn kT[2][2][4] = {
              {{&AluRotateAlu<Alu::kAdd, Alu::kAdd, false, V>,
                &AluRotateAlu<Alu::kAdd, Alu::kAnd, false, V>,
                &AluRotateAlu<Alu::kAdd, Alu::kOr, false, V>,
                &AluRotateAlu<Alu::kAdd, Alu::kXor, false, V>},
               {&AluRotateAlu<Alu::kXor, Alu::kAdd, false, V>,
                &AluRotateAlu<Alu::kXor, Alu::kAnd, false, V>,
                &AluRotateAlu<Alu::kXor, Alu::kOr, false, V>,
                &AluRotateAlu<Alu::kXor, Alu::kXor, false, V>}},
              {{&AluRotateAlu<Alu::kAdd, Alu::kAdd, true, V>,
                &AluRotateAlu<Alu::kAdd, Alu::kAnd, true, V>,
                &AluRotateAlu<Alu::kAdd, Alu::kOr, true, V>,
                &AluRotateAlu<Alu::kAdd, Alu::kXor, true, V>},
               {&AluRotateAlu<Alu::kXor, Alu::kAdd, true, V>,
                &AluRotateAlu<Alu::kXor, Alu::kAnd, true, V>,
                &AluRotateAlu<Alu::kXor, Alu::kOr, true, V>,
                &AluRotateAlu<Alu::kXor, Alu::kXor, true, V>}}};
          return kT[in_place][i0][i2];
        };
        out.insn.fn = (ry != rt && ry != d0) ? PickFwd<kFwRa, kFwRb, kFwRc>(fwd, out.insn, pick)
                                             : PickFwd<kFwRa, kFwRb>(fwd, out.insn, pick);
        out.fwd_out = static_cast<int>(GprSlot(d2));
        out.ffwd_out = kFwdKeep;
        op = Lowered{};
        op.insn = Make(&Fault, GprSlot(d0), GprSlot(rt), RB(w1));
        consumed = 3;
        return true;
      }
    }
    // 5. AluPairStore: op1 rD,rA,rB ; op2 rD,rD,rC ; stw/stwu rD, disp(rP)
    uint32_t d1, a1, b1;
    const int c1 = pair_op(w1, d1, a1, b1);
    if ((c0 == 0 || c0 == 4) && (c1 == 0 || c1 == 1 || c1 == 4) && d1 == d0 &&
        ((a1 == d0) != (b1 == d0)) && (Op(w2) == 36 || Op(w2) == 37) && RD(w2) == d0 &&
        RA(w2) != 0 && RA(w2) != d0) {
      const uint32_t rc_reg = a1 == d0 ? b1 : a1;
      const bool upd = Op(w2) == 37;
      out = Lowered{};
      out.insn = Make(nullptr, GprSlot(d0), GprSlot(a0), GprSlot(b0), GprSlot(rc_reg),
                      static_cast<uint32_t>(Simm16(w2)));
      const int i0 = c0 == 0 ? 0 : 1;
      const int i1 = c1 == 0 ? 0 : c1 == 1 ? 1 : 2;
      out.insn.fn = PickFwd<kFwRa, kFwRb, kFwRc>(fwd, out.insn, [&](auto W) -> HandlerFn {
        constexpr unsigned V = W.value;
        static constexpr HandlerFn kT[2][2][3] = {
            {{&AluPairStore<Alu::kAdd, Alu::kAdd, false, V>,
              &AluPairStore<Alu::kAdd, Alu::kMullw, false, V>,
              &AluPairStore<Alu::kAdd, Alu::kXor, false, V>},
             {&AluPairStore<Alu::kXor, Alu::kAdd, false, V>,
              &AluPairStore<Alu::kXor, Alu::kMullw, false, V>,
              &AluPairStore<Alu::kXor, Alu::kXor, false, V>}},
            {{&AluPairStore<Alu::kAdd, Alu::kAdd, true, V>,
              &AluPairStore<Alu::kAdd, Alu::kMullw, true, V>,
              &AluPairStore<Alu::kAdd, Alu::kXor, true, V>},
             {&AluPairStore<Alu::kXor, Alu::kAdd, true, V>,
              &AluPairStore<Alu::kXor, Alu::kMullw, true, V>,
              &AluPairStore<Alu::kXor, Alu::kXor, true, V>}}};
        return kT[upd][i0][i1];
      });
      out.fwd_out = static_cast<int>(GprSlot(d0));
      out.ffwd_out = kFwdKeep;
      op = Lowered{};
      op.insn = Make(&Fault, GprSlot(RA(w2)));
      consumed = 3;
      return true;
    }
  }

  // 6. RotateLwzxFast: rlwinm rT,rS,sh,mb,me (no wrap) ; lwzx rD,rX,rT (precomputed 32-bit mask)
  if (i + 1 < n && !leader[i + 1]) {
    const uint32_t w0 = words[i], w1 = words[i + 1];
    // 6a. MtctrPic: mtctr rS ; bctr / bctrl (unconditional) with 2-slot inline PIC
    if (Op(w0) == 31 && Xo10(w0) == 467 && (RA(w0) | (RB(w0) << 5)) == 9 && Op(w1) == 19 &&
        Xo10(w1) == 528 && (RD(w1) & 0x14) == 0x14) {
      const bool link = (w1 & 1) != 0;
      out = Lowered{};
      out.insn = Make(nullptr, 0, GprSlot(RD(w0)), 0, 0, pc0 + 8);
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [link](auto W) -> HandlerFn {
        return link ? &MtctrPic<true, W.value> : &MtctrPic<false, W.value>;
      });
      out.fwd_out = kFwdUnknown;
      out.ffwd_out = kFwdUnknown;
      op = Lowered{};
      const uint64_t init[2] = {kPicEmpty, kPicEmpty};
      std::memcpy(&op.insn, init, sizeof(init));
      consumed = 2;
      return true;
    }
    // 6b. RlwDotBranch: rlwinm. rA,rS,sh,mb,me ; bc cr0, target
    if (Op(w0) == 21 && RcBit(w0) && Op(w1) == 16 && !(w1 & 3) && (RD(w1) & 0x14) == 0x04 &&
        (RA(w1) >> 2) == 0 && (RA(w1) & 3) < 3) {
      const uint32_t mb = RC(w0), me = (w0 >> 1) & 0x1F;
      const bool wrap = mb > me;
      const uint32_t mask = static_cast<uint32_t>(MaskBits32(mb, me));
      const uint32_t flags = ((RA(w1) & 3) * 8u) | ((RD(w1) & 0x08) ? 0x20u : 0u);
      out = Lowered{};
      out.insn = Make(nullptr, GprSlot(RA(w0)), GprSlot(RD(w0)), RB(w0), flags, mask);
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [wrap](auto W) -> HandlerFn {
        return wrap ? &RlwDotBranch<true, W.value> : &RlwDotBranch<false, W.value>;
      });
      out.fwd_out = static_cast<int>(GprSlot(RA(w0)));
      out.ffwd_out = kFwdKeep;
      op = Lowered{};
      op.insn = Make(&Fault);
      op.has_target = true;
      op.target = pc0 + 4 + Simm16(w1 & ~3u);
      consumed = 2;
      return true;
    }
    if (Op(w0) == 21 && !RcBit(w0) && RC(w0) <= ((w0 >> 1) & 0x1F) && Op(w1) == 31 && !RcBit(w1) &&
        !(w1 & 0x400) && Xo10(w1) == 23 && RA(w1) != 0) {
      const uint32_t t = RA(w0), s1 = RA(w1), s2 = RB(w1);
      if (s1 == t || s2 == t) {
        const uint32_t other = s2 == t ? s1 : s2;
        const uint32_t mask = static_cast<uint32_t>(MaskBits32(RC(w0), (w0 >> 1) & 0x1F));
        out = Lowered{};
        out.insn = Make(nullptr, GprSlot(RD(w1)), GprSlot(t), GprSlot(RD(w0)), GprSlot(other), mask);
        out.insn.fn = PickFwd<kFwRb, kFwRc>(
            fwd, out.insn, [](auto W) -> HandlerFn { return &RotateLwzxFast<W.value>; });
        out.fwd_out = static_cast<int>(GprSlot(RD(w1)));
        out.ffwd_out = kFwdKeep;
        op = Lowered{};
        op.insn = Make(&Fault, 0, 0, RB(w0));
        consumed = 2;
        return true;
      }
    }
  }
  // 7. Wave 5 3-insn wide branch fusions: RotateCmpBranch, LoadCmpRegBranch, AddiCmpRegBranch, LfsFcmpBranch
  if (i + 2 < n && !leader[i + 1] && !leader[i + 2]) {
    const uint32_t w0 = words[i], w1 = words[i + 1], w2 = words[i + 2];
    if (Op(w2) == 16 && !(w2 & 3) && (RD(w2) & 0x14) == 0x04) {
      const uint32_t bi = RA(w2);
      const unsigned bit = bi & 3;
      const bool sense = (RD(w2) & 0x08) != 0;
      // 7a. rlwinm rT,rS,sh,mb,me (no wrap) ; cmp(l)wi crF,rT,imm ; bc crF, target
      if (Op(w0) == 21 && !RcBit(w0) && RC(w0) <= ((w0 >> 1) & 0x1F) &&
          (Op(w1) == 10 || Op(w1) == 11) && !((w1 >> 21) & 1) && RA(w1) == RA(w0)) {
        const uint32_t crf = RD(w1) >> 2;
        if (bi >> 2 == crf && bit < 3) {
          const bool is_signed = Op(w1) == 11;
          const uint32_t mask = static_cast<uint32_t>(MaskBits32(RC(w0), (w0 >> 1) & 0x1F));
          const uint32_t meta = crf | (bit << 3) | (sense ? 0x20u : 0u);
          out = Lowered{};
          out.insn = Make(nullptr, GprSlot(RA(w0)), GprSlot(RD(w0)), RB(w0), meta, mask);
          out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [is_signed](auto W) -> HandlerFn {
            return is_signed ? &RotateCmpBranch<true, W.value> : &RotateCmpBranch<false, W.value>;
          });
          out.fwd_out = static_cast<int>(GprSlot(RA(w0)));
          out.ffwd_out = kFwdKeep;
          op = Lowered{};
          op.insn = MakePacked(&Fault, 0, 0, Uimm16(w1), 0);
          op.has_target = true;
          op.target = pc0 + 8 + Simm16(w2 & ~3u);
          consumed = 3;
          return true;
        }
      }
      // 7b. lbz/lhz/lwz rD,disp(rA) ; cmp(l)w crF,rD,rB (or rB,rD) ; bc crF, target
      const uint32_t o0 = Op(w0);
      if ((o0 == 32 || o0 == 34 || o0 == 40) && RA(w0) != 0 && Op(w1) == 31 &&
          (Xo10(w1) == 0 || Xo10(w1) == 32) && !(w1 & 1) && !((w1 >> 21) & 1) &&
          (RA(w1) == RD(w0) || RB(w1) == RD(w0))) {
        const uint32_t crf = RD(w1) >> 2;
        if (bi >> 2 == crf && bit < 3) {
          const bool is_signed = Xo10(w1) == 0;
          const bool swap = RA(w1) != RD(w0);
          const uint32_t other = swap ? RA(w1) : RB(w1);
          const uint32_t meta = crf | (bit << 3) | (sense ? 0x20u : 0u);
          out = Lowered{};
          out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), GprSlot(other), meta,
                          static_cast<uint32_t>(Simm16(w0)));
          out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
            constexpr unsigned V = W.value;
            static constexpr HandlerFn kT[3][2][2] = {
                {{&LoadCmpRegBranch<uint8_t, false, false, V>,
                  &LoadCmpRegBranch<uint8_t, false, true, V>},
                 {&LoadCmpRegBranch<uint8_t, true, false, V>,
                  &LoadCmpRegBranch<uint8_t, true, true, V>}},
                {{&LoadCmpRegBranch<uint16_t, false, false, V>,
                  &LoadCmpRegBranch<uint16_t, false, true, V>},
                 {&LoadCmpRegBranch<uint16_t, true, false, V>,
                  &LoadCmpRegBranch<uint16_t, true, true, V>}},
                {{&LoadCmpRegBranch<uint32_t, false, false, V>,
                  &LoadCmpRegBranch<uint32_t, false, true, V>},
                 {&LoadCmpRegBranch<uint32_t, true, false, V>,
                  &LoadCmpRegBranch<uint32_t, true, true, V>}}};
            const unsigned sz = o0 == 34 ? 0 : o0 == 40 ? 1 : 2;
            return kT[sz][is_signed][swap];
          });
          out.fwd_out = static_cast<int>(GprSlot(RD(w0)));
          out.ffwd_out = kFwdKeep;
          op = Lowered{};
          op.insn = Make(&Fault);
          op.has_target = true;
          op.target = pc0 + 8 + Simm16(w2 & ~3u);
          consumed = 3;
          return true;
        }
      }
      // 7c. addi rD,rA,simm ; cmp(l)w crF,rD,rB (or rB,rD) ; bc crF, target
      if (o0 == 14 && RA(w0) != 0 && Op(w1) == 31 && (Xo10(w1) == 0 || Xo10(w1) == 32) &&
          !(w1 & 1) && !((w1 >> 21) & 1) && (RA(w1) == RD(w0) || RB(w1) == RD(w0))) {
        const uint32_t crf = RD(w1) >> 2;
        if (bi >> 2 == crf && bit < 3) {
          const bool is_signed = Xo10(w1) == 0;
          const bool swap = RA(w1) != RD(w0);
          const uint32_t other = swap ? RA(w1) : RB(w1);
          const uint32_t meta = crf | (bit << 3) | (sense ? 0x20u : 0u);
          out = Lowered{};
          out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), GprSlot(other), meta,
                          static_cast<uint32_t>(Simm16(w0)));
          const auto pick = [&](auto W) -> HandlerFn {
            constexpr unsigned V = W.value;
            static constexpr HandlerFn kT[2][2] = {
                {&AddiCmpRegBranch<false, false, V>, &AddiCmpRegBranch<false, true, V>},
                {&AddiCmpRegBranch<true, false, V>, &AddiCmpRegBranch<true, true, V>}};
            return kT[is_signed][swap];
          };
          out.insn.fn = (other != RD(w0)) ? PickFwd<kFwRa, kFwRb>(fwd, out.insn, pick)
                                          : PickFwd<kFwRa>(fwd, out.insn, pick);
          out.fwd_out = static_cast<int>(GprSlot(RD(w0)));
          out.ffwd_out = kFwdKeep;
          op = Lowered{};
          op.insn = Make(&Fault);
          op.has_target = true;
          op.target = pc0 + 8 + Simm16(w2 & ~3u);
          consumed = 3;
          return true;
        }
      }
      // 7d. lfs fD,disp(rA) ; fcmpu/fcmpo crF,fD,fB (or fB,fD) ; bc crF, target
      if (o0 == 48 && RA(w0) != 0 && Op(w1) == 63 && (Xo10(w1) == 0 || Xo10(w1) == 32) &&
          !(w1 & 1) && (RA(w1) == RD(w0) || RB(w1) == RD(w0))) {
        const uint32_t crf = RD(w1) >> 2;
        if (bi >> 2 == crf) {
          const bool swap = RA(w1) != RD(w0);
          const uint32_t other = swap ? RA(w1) : RB(w1);
          const uint32_t meta = crf | (bit << 3) | (sense ? 0x20u : 0u);
          out = Lowered{};
          out.insn =
              Make(nullptr, RD(w0), GprSlot(RA(w0)), other, meta, static_cast<uint32_t>(Simm16(w0)));
          out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [swap](auto W) -> HandlerFn {
            return swap ? &LfsFcmpBranch<true, W.value> : &LfsFcmpBranch<false, W.value>;
          });
          out.fwd_out = kFwdKeep;
          out.ffwd_out = static_cast<int>(RD(w0));
          op = Lowered{};
          op.insn = Make(&Fault);
          op.has_target = true;
          op.target = pc0 + 8 + Simm16(w2 & ~3u);
          consumed = 3;
          return true;
        }
      }
    }
  }
  return false;
}

bool TryFuse3(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t pc0, Lowered& out, Lowered& op,
              int fwd) {
  // 1. addi rD,rA,simm ; cmp(l)wi crF,rD,imm ; bc BO=12/4 on a bit of crF
  if (Op(w0) == 14 && RA(w0) != 0 && (Op(w1) == 10 || Op(w1) == 11) && !((w1 >> 21) & 1) &&
      RA(w1) == RD(w0) && Op(w2) == 16 && !(w2 & 3) && (RD(w2) & 0x14) == 0x04) {
    const uint32_t crf = RD(w1) >> 2, bi = RA(w2);
    const unsigned bit = bi & 3;
    if (bi >> 2 == crf && bit < 3) {
      const bool sense = RD(w2) & 0x08, is_signed = Op(w1) == 11;
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), crf, 0, Uimm16(w0) | Uimm16(w1) << 16);
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
        constexpr unsigned V = W.value;
        using Fn = HandlerFn;
#define VM_ACB(S)                                                                    \
  {                                                                                  \
    {&AddiCmpBranch<S, 0, false, V>, &AddiCmpBranch<S, 0, true, V>},                 \
        {&AddiCmpBranch<S, 1, false, V>, &AddiCmpBranch<S, 1, true, V>}, {           \
      &AddiCmpBranch<S, 2, false, V>, &AddiCmpBranch<S, 2, true, V>                  \
    }                                                                                \
  }
        static constexpr Fn kTable[2][3][2] = {VM_ACB(false), VM_ACB(true)};
#undef VM_ACB
        return kTable[is_signed][bit][sense];
      });
      out.fwd_out = static_cast<int>(GprSlot(RD(w0)));
      out.ffwd_out = kFwdKeep;
      op = Lowered{};
      op.insn = Make(&Fault, 0, 0, 0, 0, 0);
      op.has_target = true;
      op.target = pc0 + 8 + Simm16(w2 & ~3u);
      return true;
    }
  }
  // 2. lbz/lbzu/lhz/lhzu/lwz/lwzu rX,d(rA) ; cmpwi/cmplwi crF,rX,imm ; bc BO=12/4 on a bit of crF
  const uint32_t op0 = Op(w0);
  const bool load = op0 == 32 || op0 == 33 || op0 == 34 || op0 == 35 || op0 == 40 || op0 == 41;
  if (!load || RA(w0) == 0 || (Op(w1) != 10 && Op(w1) != 11) || ((w1 >> 21) & 1) ||
      RA(w1) != RD(w0) || Op(w2) != 16 || (w2 & 3) || (RD(w2) & 0x14) != 0x04)
    return false;
  const bool update = op0 & 1;
  if (update && RD(w0) == RA(w0))
    return false;
  const uint32_t crf = RD(w1) >> 2, bi = RA(w2);
  const unsigned bit = bi & 3;
  if (bi >> 2 != crf || bit == 3)
    return false;
  const bool sense = RD(w2) & 0x08, is_signed = Op(w1) == 11;
  out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), crf, 0, Uimm16(w0) | Uimm16(w1) << 16);
  const auto make = [&](auto W) -> HandlerFn {
    constexpr unsigned V = W.value;
    using Fn = HandlerFn;
    // [size][update][signed][bit][sense]
#define VM_LCB(T, U, S)                                                                \
  {                                                                                    \
    {&LoadCmpBranch<T, U, S, 0, false, V>, &LoadCmpBranch<T, U, S, 0, true, V>},       \
        {&LoadCmpBranch<T, U, S, 1, false, V>, &LoadCmpBranch<T, U, S, 1, true, V>}, { \
      &LoadCmpBranch<T, U, S, 2, false, V>, &LoadCmpBranch<T, U, S, 2, true, V>        \
    }                                                                                  \
  }
    static constexpr Fn kTable[3][2][2][3][2] = {
        {{VM_LCB(uint8_t, false, false), VM_LCB(uint8_t, false, true)},
         {VM_LCB(uint8_t, true, false), VM_LCB(uint8_t, true, true)}},
        {{VM_LCB(uint16_t, false, false), VM_LCB(uint16_t, false, true)},
         {VM_LCB(uint16_t, true, false), VM_LCB(uint16_t, true, true)}},
        {{VM_LCB(uint32_t, false, false), VM_LCB(uint32_t, false, true)},
         {VM_LCB(uint32_t, true, false), VM_LCB(uint32_t, true, true)}}};
#undef VM_LCB
    const unsigned size = op0 >= 40 ? 1 : op0 >= 34 ? 0 : 2;
    return kTable[size][update][is_signed][bit][sense];
  };
  out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, make);
  out.fwd_out = static_cast<int>(GprSlot(RD(w0)));
  out.ffwd_out = kFwdKeep;
  op = Lowered{};
  op.insn = Make(&Fault, 0, 0, 0, 0, 0);  // operands only, never run
  op.has_target = true;
  op.target = pc0 + 8 + Simm16(w2 & ~3u);
  return true;
}

/**
 * cmp(l)w(i) crF ; bc BO=12/4 on a bit of crF to pc + 8 ; addi/li rD: one branch free record.
 */
bool TryIfConvert(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t pc0, Lowered& out, int fwd) {
  const bool cmp_imm = Op(w0) == 10 || Op(w0) == 11;
  const bool cmp_reg = Op(w0) == 31 && (Xo10(w0) == 0 || Xo10(w0) == 32) && !(w0 & 1);
  if (!(cmp_imm || cmp_reg) || ((w0 >> 21) & 1) || Op(w1) != 16 || (w1 & 3) ||
      (RD(w1) & 0x14) != 0x04 || Simm16(w1 & ~3u) != 8 || Op(w2) != 14)
    return false;
  const uint32_t crf = RD(w0) >> 2, bi = RA(w1);
  const unsigned bit = bi & 3;
  if (bi >> 2 != crf || bit == 3)
    return false;
  const bool sense = RD(w1) & 0x08, li = RA(w2) == 0;
  const bool is_signed = cmp_imm ? Op(w0) == 11 : Xo10(w0) == 0;
  const uint32_t imm = Uimm16(w2) | GprSlot(RD(w2)) << 16 | (li ? 0u : GprSlot(RA(w2)) << 24);
  out.insn = cmp_imm ? MakePacked(nullptr, crf, GprSlot(RA(w0)), Uimm16(w0), imm)
                     : Make(nullptr, crf, GprSlot(RA(w0)), GprSlot(RB(w0)), 0, imm);
  const auto make = [&](auto W) -> HandlerFn {
    constexpr unsigned V = W.value;
    using Fn = HandlerFn;
#define VM_CSA(T, I, L)                                                            \
  {                                                                                \
    {&CmpSkipAddi<T, I, 0, false, L, V>, &CmpSkipAddi<T, I, 0, true, L, V>},       \
        {&CmpSkipAddi<T, I, 1, false, L, V>, &CmpSkipAddi<T, I, 1, true, L, V>}, { \
      &CmpSkipAddi<T, I, 2, false, L, V>, &CmpSkipAddi<T, I, 2, true, L, V>        \
    }                                                                              \
  }
    // [signed][imm][li][bit][sense]
    static constexpr Fn kTable[2][2][2][3][2] = {
        {{VM_CSA(uint32_t, false, false), VM_CSA(uint32_t, false, true)},
         {VM_CSA(uint32_t, true, false), VM_CSA(uint32_t, true, true)}},
        {{VM_CSA(int32_t, false, false), VM_CSA(int32_t, false, true)},
         {VM_CSA(int32_t, true, false), VM_CSA(int32_t, true, true)}}};
#undef VM_CSA
    return kTable[is_signed][cmp_imm][li][bit][sense];
  };
  out.insn.fn =
      cmp_imm ? PickFwd<kFwRa>(fwd, out.insn, make) : PickFwd<kFwRa, kFwRb>(fwd, out.insn, make);
  out.fwd_out = static_cast<int>(GprSlot(RD(w2)));
  out.ffwd_out = kFwdKeep;
  (void)pc0;
  return true;
}

/** The Uop for w and its packed 32 bits (see Uop), or false when w is not one. */
bool UopOf(uint32_t w, Uop& k, uint32_t& f) {
  uint32_t d = 0, a = 0, b = 0, aux = 0;
  const uint32_t op = Op(w);
  if (op == 31 && !RcBit(w)) {
    const uint32_t xo = Xo10(w);
    if ((xo == 266 || xo == 40) && !(w & 0x400)) {  // add, subf without OE
      k = xo == 266 ? Uop::kAdd : Uop::kSubf;
      d = RD(w), a = RA(w), b = RB(w);
    } else if (xo == 28 || xo == 444 || xo == 316) {
      k = xo == 28 ? Uop::kAnd : xo == 444 ? Uop::kOr : Uop::kXor;
      d = RA(w), a = RD(w), b = RB(w);
    } else if (xo == 824) {
      k = Uop::kSrawi;
      d = RA(w), a = RD(w), aux = RB(w);
    } else if (xo == 922 || xo == 954) {
      k = xo == 922 ? Uop::kExtsh : Uop::kExtsb;
      d = RA(w), a = RD(w);
    } else {
      return false;
    }
  } else if (op == 21 && !RcBit(w) && RC(w) <= ((w >> 1) & 0x1F)) {
    k = Uop::kRlw;
    d = RA(w), a = RD(w);
    aux = RB(w) | RC(w) << 5 | ((w >> 1) & 0x1F) << 10;
  } else if (op == 14 || op == 15) {
    k = RA(w) ? Uop::kAddi : Uop::kLi;
    d = RD(w), a = RA(w), aux = Uimm16(w) | (op == 15 ? 0x10000u : 0);
  } else if ((op == 32 || op == 40 || op == 34) && RA(w) != 0) {
    k = op == 32 ? Uop::kLwz : op == 40 ? Uop::kLhz : Uop::kLbz;
    d = RD(w), a = RA(w), aux = Uimm16(w);
  } else {
    return false;
  }
  f = GprSlot(d) | GprSlot(a) << 5 | GprSlot(b) << 10 | aux << 15;
  return true;
}

template <size_t... I>
constexpr std::array<HandlerFn, sizeof...(I)> UopPairTable(std::index_sequence<I...>) {
  constexpr size_t kN = static_cast<size_t>(Uop::kCount);
  return {&UopPair<static_cast<Uop>(I / kN), static_cast<Uop>(I % kN)>...};
}
constexpr auto kUopPairs =
    UopPairTable(std::make_index_sequence<static_cast<size_t>(Uop::kCount) *
                                          static_cast<size_t>(Uop::kCount)>{});

/** The VK of a lowered single vector record and its packed fields (see VecSlot), or -1. */
int VecKindOf(const VmInsn& in, uint32_t& f) {
  static constexpr std::pair<HandlerFn, VK> kKinds[] = {
      {&VecOp<VOp::kAddUhm>, VK::kAddUhm}, {&VecOp<VOp::kSubUhm>, VK::kSubUhm},
      {&VecOp<VOp::kAddShs>, VK::kAddShs}, {&VecOp<VOp::kSubShs>, VK::kSubShs},
      {&VecOp<VOp::kSlh>, VK::kSlh},       {&VecOp<VOp::kSrah>, VK::kSrah},
      {&VecOp<VOp::kPkshus>, VK::kPkshus}, {&VecOp<VOp::kSplat16>, VK::kSplat16},
      {&VecOp<VOp::kMrghh>, VK::kMrghh},   {&VecOp<VOp::kMrglh>, VK::kMrglh},
      {&VecArith<Vec::kPerm>, VK::kPerm},  {&VecArith<Vec::kOr>, VK::kOr},
      {&VecArith<Vec::kMadd>, VK::kMadd},  {&VecMem<false, false>, VK::kLvx},
      {&VecMem<false, true>, VK::kLvx0},   {&VecMem<true, false>, VK::kStvx},
      {&VecMem<true, true>, VK::kStvx0}};
  for (const auto& [fn, k] : kKinds) {
    if (in.fn != fn)
      continue;
    uint32_t c = 0;  // the fourth byte: vC for the three source forms, the splat immediate
    if (k == VK::kPerm || k == VK::kMadd)
      c = in.rc;
    if (k == VK::kSplat16) {
      if (static_cast<int32_t>(in.imm) != static_cast<int8_t>(in.imm))
        return -1;
      c = in.imm & 0xFF;
    }
    f = uint32_t{in.rd} | uint32_t{in.ra} << 8 | uint32_t{in.rb} << 16 | c << 24;
    return static_cast<int>(k);
  }
  return -1;
}

template <size_t... I>
constexpr std::array<HandlerFn, sizeof...(I)> VecPairTable(std::index_sequence<I...>) {
  constexpr size_t kN = static_cast<size_t>(VK::kCount);
  return {&VecPair<static_cast<VK>(I / kN), static_cast<VK>(I % kN)>...};
}
constexpr auto kVecPairs = VecPairTable(
    std::make_index_sequence<static_cast<size_t>(VK::kCount) * static_cast<size_t>(VK::kCount)>{});

/** Words that may lower to a VecPair kind: VMX, VMX128 and the X-form lvx/stvx family. */
constexpr bool MayBeVecKind(uint32_t w) {
  const uint32_t op = Op(w);
  if (op == 4 || op == 5 || op == 6)
    return true;
  const uint32_t xo = Xo10(w);
  return op == 31 && (xo == 103 || xo == 359 || xo == 231 || xo == 487);
}

/** no-op words a delay loop is made of: nop and or rX,rX,rX (priority hints). */
constexpr bool IsNoOp(uint32_t w) {
  return w == 0x60000000u ||
         (Op(w) == 31 && Xo10(w) == 444 && !RcBit(w) && RD(w) == RA(w) && RD(w) == RB(w));
}

bool TryFuse(uint32_t w0, uint32_t w1, uint32_t pc0, Lowered& out, int fwd, int ffwd) {
  out.ffwd_out = kFwdKeep;  // only FP pairs write FPRs
  // 1. lis rA,hi ; addi/ori rD,rA,lo
  if (Op(w0) == 15 && RA(w0) == 0) {
    const uint32_t ra = RD(w0);
    const int64_t hi = static_cast<int32_t>(Uimm16(w0) << 16);
    if (Op(w1) == 14 && RA(w1) == ra && ra != 0) {
      const int64_t v = hi + Simm16(w1);
      if (v >= INT32_MIN && v <= INT32_MAX) {
        out.insn = MakePacked(&LisPair, GprSlot(RD(w1)), GprSlot(ra), Uimm16(w0),
                              static_cast<uint32_t>(static_cast<int32_t>(v)));
        out.fwd_out = GprSlot(RD(w1));
        return true;
      }
    }
    if (Op(w1) == 24 && RD(w1) == ra) {  // ori rA',rS,lo with rS == ra
      const int64_t v = static_cast<int64_t>(static_cast<uint64_t>(hi) | Uimm16(w1));
      out.insn = MakePacked(&LisPair, GprSlot(RA(w1)), GprSlot(ra), Uimm16(w0),
                            static_cast<uint32_t>(static_cast<int32_t>(v)));
      out.fwd_out = GprSlot(RA(w1));
      return true;
    }
    // 1b. lis rA,hi ; lwz/lhz/lbz/ld/stw/std/lfs/lfd/stfs/stfd rD,lo(rA)
    if (ra != 0 && RA(w1) == ra) {
      const uint32_t o1 = Op(w1);
      std::optional<LisMemKind> mk;
      int32_t lo = Simm16(w1);
      if (o1 == 32)
        mk = LisMemKind::kLwz;
      else if (o1 == 40)
        mk = LisMemKind::kLhz;
      else if (o1 == 34)
        mk = LisMemKind::kLbz;
      else if (o1 == 36)
        mk = LisMemKind::kStw;
      else if (o1 == 48)
        mk = LisMemKind::kLfs;
      else if (o1 == 50)
        mk = LisMemKind::kLfd;
      else if (o1 == 52)
        mk = LisMemKind::kStfs;
      else if (o1 == 54)
        mk = LisMemKind::kStfd;
      else if (o1 == 58 && (w1 & 3) == 0) {
        mk = LisMemKind::kLd;
        lo = Simm16(w1 & ~3u);
      } else if (o1 == 62 && (w1 & 3) == 0) {
        mk = LisMemKind::kStd;
        lo = Simm16(w1 & ~3u);
      }
      if (mk) {
        const uint32_t ea = static_cast<uint32_t>(hi) + static_cast<uint32_t>(lo);
        const bool is_fp = *mk >= LisMemKind::kLfs;
        const bool is_store =
            *mk == LisMemKind::kStw || *mk == LisMemKind::kStd || *mk == LisMemKind::kStfs ||
            *mk == LisMemKind::kStfd;
        static constexpr HandlerFn kFn[] = {
            &LisMem<LisMemKind::kLwz>,  &LisMem<LisMemKind::kLhz>,  &LisMem<LisMemKind::kLbz>,
            &LisMem<LisMemKind::kLd>,   &LisMem<LisMemKind::kStw>,  &LisMem<LisMemKind::kStd>,
            &LisMem<LisMemKind::kLfs>,  &LisMem<LisMemKind::kLfd>,  &LisMem<LisMemKind::kStfs>,
            &LisMem<LisMemKind::kStfd>,
        };
        out.insn = MakePacked(kFn[static_cast<unsigned>(*mk)], is_fp ? RD(w1) : GprSlot(RD(w1)),
                              GprSlot(ra), Uimm16(w0), ea);
        if (is_fp && !is_store) {
          out.fwd_out = kFwdUnknown;
          out.ffwd_out = static_cast<int>(RD(w1));
        } else {
          out.fwd_out = is_store ? static_cast<int>(GprSlot(ra)) : static_cast<int>(GprSlot(RD(w1)));
          out.ffwd_out = kFwdKeep;
        }
        return true;
      }
    }
  }
  // 2. cmp(l)w(i) crF ; bc BO=12/4 on a bit of crF
  const bool cmp_imm = Op(w0) == 10 || Op(w0) == 11;
  const bool cmp_reg = Op(w0) == 31 && (Xo10(w0) == 0 || Xo10(w0) == 32);
  if ((cmp_imm || cmp_reg) && !((w0 >> 21) & 1) && Op(w1) == 16 && !(w1 & 3) &&
      (RD(w1) & 0x14) == 0x04) {
    const uint32_t crf = RD(w0) >> 2, bi = RA(w1);
    const unsigned bit = bi & 3;
    if (bi >> 2 == crf && bit < 3) {
      const bool sense = RD(w1) & 0x08;
      const bool is_signed = cmp_imm ? Op(w0) == 11 : Xo10(w0) == 0;
      out.insn = cmp_imm ? MakePacked(nullptr, crf, GprSlot(RA(w0)), Uimm16(w0), 0)
                         : Make(nullptr, crf, GprSlot(RA(w0)), GprSlot(RB(w0)));
      const auto make = [&](auto W) {
        return CmpBranchFor<W.value>(is_signed, cmp_imm, bit, sense);
      };
      out.insn.fn = cmp_imm ? PickFwd<kFwRa>(fwd, out.insn, make)
                            : PickFwd<kFwRa, kFwRb>(fwd, out.insn, make);
      out.fwd_out = kFwdKeep;
      out.has_target = true;
      out.target = pc0 + 4 + Simm16(w1 & ~3u);
      return true;
    }
  }
  // 3. addi rD,rA,simm ; bdnz
  if (Op(w0) == 14 && RA(w0) != 0 && Op(w1) == 16 && !(w1 & 3) && (RD(w1) & 0x16) == 0x10) {
    out.insn = MakePacked(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), Uimm16(w0), 0);
    out.insn.fn =
        PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &AddiBdnz<W.value>; });
    out.fwd_out = GprSlot(RD(w0));
    out.has_target = true;
    out.target = pc0 + 4 + Simm16(w1 & ~3u);
    return true;
  }
  // 3b. stwu rS, disp(rA) ; bdnz target
  if (Op(w0) == 37 && RA(w0) != 0 && Op(w1) == 16 && !(w1 & 3) && (RD(w1) & 0x16) == 0x10) {
    out.insn = MakePacked(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), Uimm16(w0), 0);
    out.insn.fn = PickFwd<kFwRd, kFwRa>(
        fwd, out.insn, [](auto W) -> HandlerFn { return &StwuBdnz<W.value>; });
    out.fwd_out = kFwdUnknown;
    out.has_target = true;
    out.target = pc0 + 4 + Simm16(w1 & ~3u);
    return true;
  }
  // 4. lwz/stw rD,d(rA) ; addi rA,rA,step
  if ((Op(w0) == 32 || Op(w0) == 36) && RA(w0) != 0 && Op(w1) == 14 && RD(w1) == RA(w0) &&
      RA(w1) == RA(w0)) {
    const uint32_t imm = Uimm16(w0) | (Uimm16(w1) << 16);
    const bool store = Op(w0) == 36;
    out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), 0, 0, imm);
    out.insn.fn =
        store ? PickFwd<kFwRd, kFwRa>(fwd, out.insn,
                                      [](auto W) -> HandlerFn { return &WordStep<true, W.value>; })
              : PickFwd<kFwRa>(fwd, out.insn,
                               [](auto W) -> HandlerFn { return &WordStep<false, W.value>; });
    out.fwd_out = store ? GprSlot(RA(w0)) : GprSlot(RD(w0));
    return true;
  }
  // 4b. Two lwz, stw, lfs, stfs, lfd or stfd off one base (struct fields, register saves).
  const uint32_t op0 = Op(w0);
  if (op0 == Op(w1) && (op0 == 32 || op0 == 36 || (op0 >= 48 && op0 <= 55 && !(op0 & 1))) &&
      RA(w0) != 0 && RA(w1) == RA(w0) && !(op0 == 32 && RD(w0) == RA(w0))) {
    const bool fpr = op0 >= 48, store = op0 == 36 || op0 >= 52;
    const uint32_t imm = Uimm16(w0) | (Uimm16(w1) << 16);
    out.insn = fpr ? Make(nullptr, RD(w0), GprSlot(RA(w0)), 0, RD(w1), imm)
                   : Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), 0, GprSlot(RD(w1)), imm);
    out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
      constexpr unsigned V = W.value;
      if (!fpr)
        return store ? &WordPair<true, V> : &WordPair<false, V>;
      const bool single = op0 == 48 || op0 == 52;
      return single ? (store ? &FpPair<true, true, V> : &FpPair<true, false, V>)
                    : (store ? &FpPair<false, true, V> : &FpPair<false, false, V>);
    });
    out.fwd_out = fpr || store ? kFwdKeep : static_cast<int>(GprSlot(RD(w1)));
    out.ffwd_out = fpr && !store ? static_cast<int>(RD(w1)) : kFwdKeep;
    return true;
  }
  // 4b2. Mixed narrow loads off one base: (lhz,lbz), (lhz,lhz), (lbz,lbz), (lwz,lhz), (lwz,lbz)
  if (RA(w0) != 0 && RA(w1) == RA(w0) && RD(w0) != RA(w0) &&
      (op0 == 32 || op0 == 34 || op0 == 40) &&
      (Op(w1) == 34 || Op(w1) == 40)) {
    const uint32_t op1 = Op(w1);
    const uint32_t imm = Uimm16(w0) | (Uimm16(w1) << 16);
    out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), 0, GprSlot(RD(w1)), imm);
    out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [&](auto W) -> HandlerFn {
      constexpr unsigned V = W.value;
      if (op0 == 40 && op1 == 34)
        return &MixedLoadPair<uint16_t, uint8_t, V>;
      if (op0 == 40 && op1 == 40)
        return &MixedLoadPair<uint16_t, uint16_t, V>;
      if (op0 == 34 && op1 == 34)
        return &MixedLoadPair<uint8_t, uint8_t, V>;
      if (op0 == 32 && op1 == 40)
        return &MixedLoadPair<uint32_t, uint16_t, V>;
      if (op0 == 32 && op1 == 34)
        return &MixedLoadPair<uint32_t, uint8_t, V>;
      return &MixedLoadPair<uint8_t, uint16_t, V>;
    });
    out.fwd_out = static_cast<int>(GprSlot(RD(w1)));
    return true;
  }
  // 4c. fcmpu/fcmpo crF ; bc BO=12/4 on a bit of crF
  if (Op(w0) == 63 && (Xo10(w0) == 0 || Xo10(w0) == 32) && !(w0 & 1) && Op(w1) == 16 && !(w1 & 3) &&
      (RD(w1) & 0x14) == 0x04 && RA(w1) >> 2 == RD(w0) >> 2) {
    const unsigned bit = RA(w1) & 3;
    const bool sense = RD(w1) & 0x08;
    out.insn = Make(nullptr, RD(w0) >> 2, RA(w0), RB(w0));
    out.insn.fn = PickFwd<kFwRa, kFwRb>(ffwd, out.insn, [&](auto W) -> HandlerFn {
      constexpr unsigned V = W.value;
      static constexpr HandlerFn kTable[4][2] = {
          {&FcmpBranch<0, false, V>, &FcmpBranch<0, true, V>},
          {&FcmpBranch<1, false, V>, &FcmpBranch<1, true, V>},
          {&FcmpBranch<2, false, V>, &FcmpBranch<2, true, V>},
          {&FcmpBranch<3, false, V>, &FcmpBranch<3, true, V>}};
      return kTable[bit][sense];
    });
    out.fwd_out = kFwdKeep;
    out.ffwd_out = kFwdKeep;
    out.has_target = true;
    out.target = pc0 + 4 + Simm16(w1 & ~3u);
    return true;
  }
  // 4d. Two consecutive single-precision FP ops (fadds, fsubs, fmuls, fmadds, fneg)
  const auto fp_s_kind = [](uint32_t w) -> int {
    if (RcBit(w))
      return -1;
    if (Op(w) == 59) {
      const uint32_t xo5 = (w >> 1) & 0x1F;
      return xo5 == 21 ? 0 : xo5 == 20 ? 1 : xo5 == 25 ? 2 : xo5 == 29 ? 3 : -1;
    }
    if (Op(w) == 63 && Xo10(w) == 40)
      return 4;
    return -1;
  };
  if (const int fk0 = fp_s_kind(w0), fk1 = fp_s_kind(w1); fk0 >= 0 && fk1 >= 0) {
    static constexpr HandlerFn kFp2[5][5] = {
        {&FpPairArith<Fp::kAdd, Fp::kAdd>, &FpPairArith<Fp::kAdd, Fp::kSub>,
         &FpPairArith<Fp::kAdd, Fp::kMul>, &FpPairArith<Fp::kAdd, Fp::kMadd>,
         &FpPairArith<Fp::kAdd, Fp::kNeg>},
        {&FpPairArith<Fp::kSub, Fp::kAdd>, &FpPairArith<Fp::kSub, Fp::kSub>,
         &FpPairArith<Fp::kSub, Fp::kMul>, &FpPairArith<Fp::kSub, Fp::kMadd>,
         &FpPairArith<Fp::kSub, Fp::kNeg>},
        {&FpPairArith<Fp::kMul, Fp::kAdd>, &FpPairArith<Fp::kMul, Fp::kSub>,
         &FpPairArith<Fp::kMul, Fp::kMul>, &FpPairArith<Fp::kMul, Fp::kMadd>,
         &FpPairArith<Fp::kMul, Fp::kNeg>},
        {&FpPairArith<Fp::kMadd, Fp::kAdd>, &FpPairArith<Fp::kMadd, Fp::kSub>,
         &FpPairArith<Fp::kMadd, Fp::kMul>, &FpPairArith<Fp::kMadd, Fp::kMadd>,
         &FpPairArith<Fp::kMadd, Fp::kNeg>},
        {&FpPairArith<Fp::kNeg, Fp::kAdd>, &FpPairArith<Fp::kNeg, Fp::kSub>,
         &FpPairArith<Fp::kNeg, Fp::kMul>, &FpPairArith<Fp::kNeg, Fp::kMadd>,
         &FpPairArith<Fp::kNeg, Fp::kNeg>}};
    const uint32_t m1 = RD(w1) | (RA(w1) << 8) | (RB(w1) << 16) | (RC(w1) << 24);
    out.insn = Make(kFp2[fk0][fk1], RD(w0), RA(w0), RB(w0), RC(w0), m1);
    out.fwd_out = kFwdKeep;
    out.ffwd_out = static_cast<int>(RD(w1));
    return true;
  }
  // 5. vspltw vT,vB,k ; vmulfp128/vmaddfp128 vD,vA,vT
  if (Op(w0) == 4 && (w0 & 0x7FF) == 652 && Op(w1) == 5 &&
      ((w1 & 0x3D0) == 0x0D0 || (w1 & 0x3D0) == 0x090) && VB128(w1) == RD(w0)) {
    static constexpr HandlerFn kFused[2][4] = {
        {&SplatMul<false, 0>, &SplatMul<false, 1>, &SplatMul<false, 2>, &SplatMul<false, 3>},
        {&SplatMul<true, 0>, &SplatMul<true, 1>, &SplatMul<true, 2>, &SplatMul<true, 3>}};
    const bool madd = (w1 & 0x3D0) == 0x0D0;
    out.insn = Make(kFused[madd][RA(w0) & 3], VD128(w1), VA128(w1), RB(w0), RD(w0));
    out.fwd_out = kFwdKeep;
    return true;
  }
  // 6. rlwinm rT,rS,sh,mb,me (no wrap) ; add/or/xor/and rD,rX,rT or lwzx rD,rX,rT
  if (Op(w0) == 21 && !RcBit(w0) && RC(w0) <= ((w0 >> 1) & 0x1F) && Op(w1) == 31 && !RcBit(w1) &&
      !(w1 & 0x400)) {
    const uint32_t t = RA(w0);
    const uint32_t imm = RB(w0) | RC(w0) << 8 | ((w0 >> 1) & 0x1F) << 16;
    const uint32_t xo = Xo10(w1);
    // XO-form add and lwzx name rD first; the logical X-forms write rA from rS and rB.
    const bool logical = xo == 444 || xo == 316 || xo == 28;
    const uint32_t dst = logical ? RA(w1) : RD(w1);
    const uint32_t s1 = logical ? RD(w1) : RA(w1), s2 = RB(w1);
    const auto make = [xo](auto W) -> HandlerFn {
      constexpr unsigned V = W.value;
      if (xo == 266)
        return &RotateAlu<Alu::kAdd, V>;
      if (xo == 444)
        return &RotateAlu<Alu::kOr, V>;
      if (xo == 316)
        return &RotateAlu<Alu::kXor, V>;
      if (xo == 28)
        return &RotateAlu<Alu::kAnd, V>;
      return &RotateLwzx<V>;
    };
    const bool fusible =
        xo == 266 || xo == 444 || xo == 316 || xo == 28 || (xo == 23 && RA(w1) != 0);
    if (fusible && (s1 == t || s2 == t)) {
      const uint32_t other = s2 == t ? s1 : s2;
      out.insn = Make(nullptr, GprSlot(dst), GprSlot(t), GprSlot(RD(w0)), GprSlot(other), imm);
      out.insn.fn = PickFwd<kFwRb, kFwRc>(fwd, out.insn, make);
      out.fwd_out = GprSlot(dst);
      return true;
    }
  }
  // 6b. srawi rT,rS,sh (no Rc) ; add/or/xor/and rD,rX,rT (no Rc)
  if (Op(w0) == 31 && Xo10(w0) == 824 && !RcBit(w0) && Op(w1) == 31 && !RcBit(w1) &&
      !(w1 & 0x400)) {
    const uint32_t t = RA(w0), xo = Xo10(w1);
    const bool logical = xo == 444 || xo == 316 || xo == 28;
    if (xo == 266 || logical) {
      const uint32_t dst = logical ? RA(w1) : RD(w1);
      const uint32_t s1 = logical ? RD(w1) : RA(w1), s2 = RB(w1);
      if (s1 == t || s2 == t) {
        const uint32_t other = s2 == t ? s1 : s2;
        out.insn = Make(nullptr, GprSlot(dst), GprSlot(t), GprSlot(RD(w0)), GprSlot(other), RB(w0));
        out.insn.fn = PickFwd<kFwRb, kFwRc>(fwd, out.insn, [xo](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          if (xo == 266)
            return &SrawiAlu<Alu::kAdd, V>;
          if (xo == 444)
            return &SrawiAlu<Alu::kOr, V>;
          if (xo == 316)
            return &SrawiAlu<Alu::kXor, V>;
          return &SrawiAlu<Alu::kAnd, V>;
        });
        out.fwd_out = GprSlot(dst);
        return true;
      }
    }
  }
  // 6c. Two consecutive mr (or rD,rS,rS without Rc)
  const auto is_mr = [](uint32_t w, uint32_t& dst, uint32_t& src) {
    if (Op(w) != 31 || Xo10(w) != 444 || RcBit(w) || RD(w) != RB(w))
      return false;
    dst = RA(w);
    src = RD(w);
    return true;
  };
  uint32_t md0, ms0, md1, ms1;
  if (is_mr(w0, md0, ms0) && is_mr(w1, md1, ms1)) {
    out.insn = Make(nullptr, GprSlot(md0), GprSlot(ms0), GprSlot(md1), GprSlot(ms1));
    out.insn.fn = PickFwd<kFwRa, kFwRc>(
        fwd, out.insn, [](auto W) -> HandlerFn { return &MrPair<W.value>; });
    out.fwd_out = GprSlot(md1);
    return true;
  }
  // 7. Two of add/mullw/and/or/xor into one register, the second reading the first's result once.
  const auto pair_op = [](uint32_t w, uint32_t& d, uint32_t& s1, uint32_t& s2) {
    if (Op(w) != 31 || RcBit(w) || (w & 0x400))
      return -1;
    const uint32_t xo = Xo10(w);
    const int k = xo == 266 ? 0 : xo == 235 ? 1 : xo == 28 ? 2 : xo == 444 ? 3 : xo == 316 ? 4 : -1;
    const bool logical = k >= 2;  // X-form logicals write rA from rS and rB
    d = logical ? RA(w) : RD(w);
    s1 = logical ? RD(w) : RA(w);
    s2 = RB(w);
    return k;
  };
  uint32_t d0, a0, b0, d1, a1, b1;
  const int k0 = pair_op(w0, d0, a0, b0), k1 = pair_op(w1, d1, a1, b1);
  if (k0 >= 0 && k1 >= 0 && d1 == d0 && (a1 == d0) != (b1 == d0)) {
    out.insn = Make(nullptr, GprSlot(d0), GprSlot(a0), GprSlot(b0), GprSlot(a1 == d0 ? b1 : a1));
    out.insn.fn = PickFwd<kFwRa, kFwRb, kFwRc>(
        fwd, out.insn, [k0, k1](auto W) { return AluPairFor<W.value>(k0, k1); });
    out.fwd_out = GprSlot(d0);
    return true;
  }
  // 7b. Two ALU ops with different destinations (e.g. mullw rT,rA,rB ; add rD,rD,rT)
  if ((k0 == 0 || k0 == 1 || k0 == 4) && (k1 == 0 || k1 == 4) && d1 != d0 &&
      ((a1 == d1 && b1 == d0) || (b1 == d1 && a1 == d0))) {
    out.insn = Make(nullptr, GprSlot(d1), GprSlot(a0), GprSlot(b0), GprSlot(d0));
    const int i0 = k0 == 0 ? 0 : k0 == 1 ? 1 : 2;
    const int i1 = k1 == 0 ? 0 : 1;
    out.insn.fn = PickFwd<kFwRa, kFwRb, kFwRd>(fwd, out.insn, [i0, i1](auto W) -> HandlerFn {
      constexpr unsigned V = W.value;
      static constexpr HandlerFn kT[3][2] = {
          {&AluPairDiff<Alu::kAdd, Alu::kAdd, V>, &AluPairDiff<Alu::kAdd, Alu::kXor, V>},
          {&AluPairDiff<Alu::kMullw, Alu::kAdd, V>, &AluPairDiff<Alu::kMullw, Alu::kXor, V>},
          {&AluPairDiff<Alu::kXor, Alu::kAdd, V>, &AluPairDiff<Alu::kXor, Alu::kXor, V>}};
      return kT[i0][i1];
    });
    out.fwd_out = GprSlot(d1);
    return true;
  }
  // 7c. ALU op followed by stw/stwu of its result (rP != rD and rP != 0)
  if ((k0 == 0 || k0 == 1 || k0 == 2 || k0 == 3 || k0 == 4) &&
      (Op(w1) == 36 || Op(w1) == 37) && RD(w1) == d0 && RA(w1) != 0 && RA(w1) != d0) {
    const bool upd = Op(w1) == 37;
    out.insn = Make(nullptr, GprSlot(d0), GprSlot(a0), GprSlot(b0), GprSlot(RA(w1)),
                    static_cast<uint32_t>(Simm16(w1)));
    out.insn.fn = PickFwd<kFwRa, kFwRb>(fwd, out.insn, [k0, upd](auto W) -> HandlerFn {
      constexpr unsigned V = W.value;
      static constexpr HandlerFn kT[2][5] = {
          {&AluStore<Alu::kAdd, false, V>, &AluStore<Alu::kMullw, false, V>,
           &AluStore<Alu::kAnd, false, V>, &AluStore<Alu::kOr, false, V>,
           &AluStore<Alu::kXor, false, V>},
          {&AluStore<Alu::kAdd, true, V>, &AluStore<Alu::kMullw, true, V>,
           &AluStore<Alu::kAnd, true, V>, &AluStore<Alu::kOr, true, V>,
           &AluStore<Alu::kXor, true, V>}};
      return kT[upd][k0];
    });
    out.fwd_out = GprSlot(d0);
    return true;
  }
  // 8. Two ld or two std off one base (64-bit register saves/restores & copies)
  if ((Op(w0) == 58 || Op(w0) == 62) && Op(w1) == Op(w0) && (w0 & 3) == 0 && (w1 & 3) == 0 &&
      RA(w0) != 0 && RA(w1) == RA(w0) && !(Op(w0) == 58 && RD(w0) == RA(w0))) {
    const bool store = Op(w0) == 62;
    const uint32_t imm = (Uimm16(w0) & ~3u) | ((Uimm16(w1) & ~3u) << 16);
    out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), 0, GprSlot(RD(w1)), imm);
    out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [store](auto W) -> HandlerFn {
      return store ? &DwordPair<true, W.value> : &DwordPair<false, W.value>;
    });
    out.fwd_out = store ? kFwdKeep : static_cast<int>(GprSlot(RD(w1)));
    return true;
  }
  // 9. mtlr rX ; blr (unconditional)
  if (Op(w0) == 31 && Xo10(w0) == 467 && (RA(w0) | (RB(w0) << 5)) == 8 && w1 == 0x4E800020u) {
    out.insn = Make(nullptr, 0, GprSlot(RD(w0)));
    out.insn.fn =
        PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &MtlrBlr<W.value>; });
    out.fwd_out = kFwdUnknown;
    return true;
  }
  // 10. CR0-setting dot ops + bc cr0: addic. / andi. / add. / subf. / and. / or.(mr.) ; bc
  if (Op(w1) == 16 && !(w1 & 3) && (RD(w1) & 0x14) == 0x04 && (RA(w1) >> 2) == 0 &&
      (RA(w1) & 3) < 3) {
    const unsigned bit = RA(w1) & 3;
    const bool sense = (RD(w1) & 0x08) != 0;
    const uint32_t target = pc0 + 4 + Simm16(w1 & ~3u);
    if (Op(w0) == 13) {  // addic. rD, rA, simm16 ; bc cr0
      out.insn = MakePacked(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), Uimm16(w0), 0);
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [bit, sense](auto W) -> HandlerFn {
        constexpr unsigned V = W.value;
        static constexpr HandlerFn kT[3][2] = {
            {&AddicRcBranch<0, false, V>, &AddicRcBranch<0, true, V>},
            {&AddicRcBranch<1, false, V>, &AddicRcBranch<1, true, V>},
            {&AddicRcBranch<2, false, V>, &AddicRcBranch<2, true, V>}};
        return kT[bit][sense];
      });
      out.fwd_out = static_cast<int>(GprSlot(RD(w0)));
      out.has_target = true;
      out.target = target;
      return true;
    }
    if (Op(w0) == 28) {  // andi. rA, rS, uimm16 ; bc cr0
      out.insn = MakePacked(nullptr, GprSlot(RA(w0)), GprSlot(RD(w0)), Uimm16(w0), 0);
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, [bit, sense](auto W) -> HandlerFn {
        constexpr unsigned V = W.value;
        static constexpr HandlerFn kT[3][2] = {
            {&AndiRcBranch<0, false, V>, &AndiRcBranch<0, true, V>},
            {&AndiRcBranch<1, false, V>, &AndiRcBranch<1, true, V>},
            {&AndiRcBranch<2, false, V>, &AndiRcBranch<2, true, V>}};
        return kT[bit][sense];
      });
      out.fwd_out = static_cast<int>(GprSlot(RA(w0)));
      out.has_target = true;
      out.target = target;
      return true;
    }
    if (Op(w0) == 31 && RcBit(w0) && !(w0 & 0x400)) {
      const uint32_t xo = Xo10(w0);
      if (xo == 266 || xo == 40 || xo == 28 || xo == 444) {
        const bool logical = xo == 28 || xo == 444;
        const uint32_t dst = logical ? RA(w0) : RD(w0);
        const uint32_t s1 = logical ? RD(w0) : RA(w0);
        const uint32_t s2 = RB(w0);
        const uint32_t flags = (bit * 8u) | (sense ? 0x20u : 0u);
        out.insn = Make(nullptr, GprSlot(dst), GprSlot(s1), GprSlot(s2), flags, 0);
        out.insn.fn = PickFwd<kFwRa, kFwRb>(fwd, out.insn, [xo](auto W) -> HandlerFn {
          constexpr unsigned V = W.value;
          if (xo == 266)
            return &AluDotBranch<Alu::kAdd, V>;
          if (xo == 40)
            return &AluDotBranch<Alu::kSubf, V>;
          if (xo == 28)
            return &AluDotBranch<Alu::kAnd, V>;
          return &AluDotBranch<Alu::kOr, V>;
        });
        out.fwd_out = static_cast<int>(GprSlot(dst));
        out.has_target = true;
        out.target = target;
        return true;
      }
    }
  }
  // 11. Two consecutive addi/li (2 guest insns -> 1 16-byte record)
  if (Op(w0) == 14 && Op(w1) == 14) {
    const bool li0 = RA(w0) == 0, li1 = RA(w1) == 0;
    const uint32_t d0_slot = GprSlot(RD(w0));
    const uint32_t a0_slot = li0 ? 0u : GprSlot(RA(w0));
    const uint32_t d1_slot = GprSlot(RD(w1));
    const uint32_t a1_slot = li1 ? 0u : GprSlot(RA(w1));
    out.insn = Make(nullptr, d0_slot, a0_slot, d1_slot, a1_slot, Uimm16(w0) | (Uimm16(w1) << 16));
    const auto make = [li0, li1](auto W) -> HandlerFn {
      constexpr unsigned V = W.value;
      if (li0)
        return li1 ? &AddiPair<true, true, kFwNone> : &AddiPair<true, false, V>;
      return li1 ? &AddiPair<false, true, V> : &AddiPair<false, false, V>;
    };
    if (li0 && li1)
      out.insn.fn = &AddiPair<true, true, kFwNone>;
    else if (li0)
      out.insn.fn = (a1_slot != d0_slot) ? PickFwd<kFwRc>(fwd, out.insn, make)
                                         : &AddiPair<true, false, kFwNone>;
    else if (li1)
      out.insn.fn = PickFwd<kFwRa>(fwd, out.insn, make);
    else
      out.insn.fn = (a1_slot != d0_slot) ? PickFwd<kFwRa, kFwRc>(fwd, out.insn, make)
                                         : PickFwd<kFwRa>(fwd, out.insn, make);
    out.fwd_out = static_cast<int>(d1_slot);
    return true;
  }
  // 12. lwz rD, d(rA) followed by rlwinm (no wrap) / mr / li / addi rD2, rD, simm
  if (Op(w0) == 32 && RA(w0) != 0) {
    if (Op(w1) == 21 && !RcBit(w1) && RC(w1) <= ((w1 >> 1) & 0x1F) && RD(w1) == RD(w0)) {
      const uint32_t imm = Uimm16(w0) | (RC(w1) << 16) | (((w1 >> 1) & 0x1F) << 21);
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), GprSlot(RA(w1)), RB(w1), imm);
      out.insn.fn =
          PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &LwzRlw<W.value>; });
      out.fwd_out = static_cast<int>(GprSlot(RA(w1)));
      return true;
    }
    uint32_t md = 0, ms = 0;
    if (is_mr(w1, md, ms)) {
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), GprSlot(md), GprSlot(ms),
                      static_cast<uint32_t>(Simm16(w0)));
      out.insn.fn =
          (ms != RD(w0))
              ? PickFwd<kFwRa, kFwRc>(fwd, out.insn,
                                      [](auto W) -> HandlerFn { return &LwzMr<W.value>; })
              : PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &LwzMr<W.value>; });
      out.fwd_out = static_cast<int>(GprSlot(md));
      return true;
    }
    if (Op(w1) == 14 && RA(w1) == 0) {
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), GprSlot(RD(w1)), 0,
                      Uimm16(w0) | (Uimm16(w1) << 16));
      out.insn.fn =
          PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &LwzLi<W.value>; });
      out.fwd_out = static_cast<int>(GprSlot(RD(w1)));
      return true;
    }
    if (Op(w1) == 14 && RA(w1) == RD(w0) && RD(w0) != 0) {
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), GprSlot(RD(w1)), 0,
                      Uimm16(w0) | (Uimm16(w1) << 16));
      out.insn.fn =
          PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &LwzAddi<W.value>; });
      out.fwd_out = static_cast<int>(GprSlot(RD(w1)));
      return true;
    }
  }
  // 13. addi rT, rA, simm ; lwz/stw rD, d(rT)  |  li rD, simm ; stw rD, d(rA)
  if (Op(w0) == 14) {
    if (RA(w0) != 0 && RD(w0) != 0 && (Op(w1) == 32 || Op(w1) == 36) && RA(w1) == RD(w0)) {
      const bool store = Op(w1) == 36;
      out.insn = Make(nullptr, GprSlot(RD(w1)), GprSlot(RA(w0)), GprSlot(RD(w0)), 0,
                      Uimm16(w0) | (Uimm16(w1) << 16));
      out.insn.fn =
          (store && RD(w1) != RD(w0))
              ? PickFwd<kFwRa, kFwRd>(fwd, out.insn,
                                      [](auto W) -> HandlerFn { return &AddiMem<true, W.value>; })
              : PickFwd<kFwRa>(fwd, out.insn, [store](auto W) -> HandlerFn {
                  return store ? &AddiMem<true, W.value> : &AddiMem<false, W.value>;
                });
      out.fwd_out = store ? static_cast<int>(GprSlot(RD(w0))) : static_cast<int>(GprSlot(RD(w1)));
      return true;
    }
    if (RA(w0) == 0 && Op(w1) == 36 && RD(w1) == RD(w0) && RA(w1) != 0) {
      out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w1)), 0, 0,
                      Uimm16(w0) | (Uimm16(w1) << 16));
      out.insn.fn = (RA(w1) != RD(w0))
                        ? PickFwd<kFwRa>(fwd, out.insn,
                                         [](auto W) -> HandlerFn { return &LiStw<W.value>; })
                        : &LiStw<kFwNone>;
      out.fwd_out = static_cast<int>(GprSlot(RD(w0)));
      return true;
    }
  }
  // 14. li/mr/addi followed by blr or unconditional relative b target
  if (w1 == 0x4E800020u) {
    if (Op(w0) == 14) {
      if (RA(w0) == 0) {
        out.insn = Make(&LiBlr, GprSlot(RD(w0)), 0, 0, 0, static_cast<uint32_t>(Simm16(w0)));
      } else {
        out.insn = Make(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), 0, 0,
                        static_cast<uint32_t>(Simm16(w0)));
        out.insn.fn =
            PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &AddiBlr<W.value>; });
      }
      out.fwd_out = kFwdUnknown;
      return true;
    }
    uint32_t md = 0, ms = 0;
    if (is_mr(w0, md, ms)) {
      out.insn = Make(nullptr, GprSlot(md), GprSlot(ms));
      out.insn.fn =
          PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &MrBlr<W.value>; });
      out.fwd_out = kFwdUnknown;
      return true;
    }
  }
  if (Op(w1) == 18 && !(w1 & 3)) {
    int32_t li = static_cast<int32_t>(w1 & 0x03FFFFFC);
    li = (li << 6) >> 6;
    const uint32_t target = pc0 + 4 + li;
    if (Op(w0) == 14) {
      if (RA(w0) == 0) {
        out.insn = MakePacked(&LiJump, GprSlot(RD(w0)), 0, Uimm16(w0), 0);
      } else {
        out.insn = MakePacked(nullptr, GprSlot(RD(w0)), GprSlot(RA(w0)), Uimm16(w0), 0);
        out.insn.fn =
            PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &AddiJump<W.value>; });
      }
      out.fwd_out = kFwdUnknown;
      out.has_target = true;
      out.target = target;
      return true;
    }
    uint32_t md = 0, ms = 0;
    if (is_mr(w0, md, ms)) {
      out.insn = Make(nullptr, GprSlot(md), GprSlot(ms));
      out.insn.fn =
          PickFwd<kFwRa>(fwd, out.insn, [](auto W) -> HandlerFn { return &MrJump<W.value>; });
      out.fwd_out = kFwdUnknown;
      out.has_target = true;
      out.target = target;
      return true;
    }
  }
  // 15. Any two simple integer ops or D-form loads (independent or not) in one record. Last, so
  //     every specialised pair above wins.
  Uop u0, u1;
  uint32_t uf0, uf1;
  if (UopOf(w0, u0, uf0) && UopOf(w1, u1, uf1)) {
    out.insn = Make(kUopPairs[static_cast<size_t>(u0) * static_cast<size_t>(Uop::kCount) +
                              static_cast<size_t>(u1)],
                    uf0 & 0xFF, (uf0 >> 8) & 0xFF, (uf0 >> 16) & 0xFF, uf0 >> 24, uf1);
    out.fwd_out = static_cast<int>(uf1 & 31);
    return true;
  }
  return false;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// NativePatternMatcher

namespace {

void HookByteMemset(PPCContext& c, uint8_t* base) {
  const uint32_t n = c.r5.u32;
  c.cr0.Compare<uint32_t>(n, 0, c.xer);
  if (n == 0)
    return;
  std::memset(base + c.r3.u32, c.r4.u8, n);
  c.ctr.u64 = c.r5.u64 - n;
  c.r3.s64 += n;
}

void HookByteMemcpy(PPCContext& c, uint8_t* base) {
  const uint32_t n = c.r5.u32;
  c.cr0.Compare<uint32_t>(n, 0, c.xer);
  if (n == 0)
    return;
  const uint32_t dst = c.r3.u32, src = c.r4.u32;
  if (dst > src && dst - src < n) {
    for (uint32_t i = 0; i < n; ++i)
      base[dst + i] = base[src + i];  // forward overlap semantics
  } else {
    std::memmove(base + dst, base + src, n);
  }
  c.r6.u64 = base[dst + n - 1];
  c.ctr.u64 = c.r5.u64 - n;
  c.r3.s64 += n;
  c.r4.s64 += n;
}

}  // namespace

const std::vector<uint32_t>& NativePatternMatcher::XdkByteMemset() {
  static const std::vector<uint32_t> kWords = {0x28050000, 0x4D820020, 0x7CA903A6, 0x98830000,
                                               0x38630001, 0x4200FFF8, 0x4E800020};
  return kWords;
}

const std::vector<uint32_t>& NativePatternMatcher::XdkByteMemcpy() {
  static const std::vector<uint32_t> kWords = {0x28050000, 0x4D820020, 0x7CA903A6,
                                               0x88C40000, 0x98C30000, 0x38840001,
                                               0x38630001, 0x4200FFF0, 0x4E800020};
  return kWords;
}

NativePatternMatcher NativePatternMatcher::WithDefaults() {
  NativePatternMatcher m;
  m.Add({"xdk_byte_memset", XdkByteMemset(), {}, &HookByteMemset});
  m.Add({"xdk_byte_memcpy", XdkByteMemcpy(), {}, &HookByteMemcpy});
  return m;
}

const NativePatternMatcher::Pattern* NativePatternMatcher::Match(const uint8_t* base,
                                                                 uint32_t pc) const {
  for (const auto& p : patterns_) {
    bool ok = true;
    for (size_t i = 0; ok && i < p.words.size(); ++i) {
      uint32_t w;
      std::memcpy(&w, base + pc + 4 * i, 4);
      w = std::byteswap(w);
      const uint32_t mask = i < p.masks.size() ? p.masks[i] : 0xFFFFFFFFu;
      ok = (w & mask) == (p.words[i] & mask);
    }
    if (ok)
      return &p;
  }
  return nullptr;
}

// ---------------------------------------------------------------------------------------------
// Vm

namespace {

struct ThreadFault {
  uint32_t pc = 0;
  uint32_t word = 0;
  bool faulted = false;
};
thread_local ThreadFault t_fault;

VmInsn MakeStub(uint32_t target) {
  return Make(&ExitStub, target & 0xFF, (target >> 8) & 0xFF, (target >> 16) & 0xFF, target >> 24,
              0);
}

}  // namespace

Vm::Vm(VmOptions options) : host_fns_(new HostFn[kMaxHostFunctions]()), options_(options) {
  std::memset(return_cache_, 0, sizeof(return_cache_));
  // Reserve twice the arena and trim it to an arena aligned block, so Owner() can find the Vm
  // from any instruction pointer by masking. The pages are read/write data, never executable.
  mapping_size_ = kArenaBytes * 2;
  void* p = mmap(nullptr, mapping_size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) {
    std::fprintf(stderr, "rexppc-vm: arena reservation failed\n");
    std::abort();
  }
  const uintptr_t start = reinterpret_cast<uintptr_t>(p);
  const uintptr_t aligned = (start + kArenaBytes - 1) & ~(kArenaBytes - 1);
  if (aligned > start)
    munmap(p, aligned - start);
  const uintptr_t tail = aligned + kArenaBytes;
  if (start + mapping_size_ > tail)
    munmap(reinterpret_cast<void*>(tail), start + mapping_size_ - tail);
  mapping_ = reinterpret_cast<void*>(aligned);
  mapping_size_ = kArenaBytes;
  arena_ = static_cast<VmInsn*>(mapping_);
  *reinterpret_cast<Vm**>(arena_) = this;
  arena_used_ = 1;
}

Vm::~Vm() {
  munmap(mapping_, mapping_size_);
}

void Vm::RegisterHostFunction(uint32_t pc, HostFn fn) {
  std::lock_guard lock(mutex_);
  RegisterHostFunctionLocked(pc, fn);
}

void Vm::RegisterHostFunctionLocked(uint32_t pc, HostFn fn) {
  if (auto it = host_index_.find(pc); it != host_index_.end()) {
    host_fns_[it->second] = fn;
    return;
  }
  if (host_count_ == kMaxHostFunctions) {
    std::fprintf(stderr, "rexppc-vm: more than %zu host functions\n", kMaxHostFunctions);
    std::abort();
  }
  host_fns_[host_count_] = fn;
  host_index_[pc] = host_count_++;
}

bool Vm::IsHostFunction(uint32_t pc) const {
  std::lock_guard lock(mutex_);
  return host_index_.contains(pc);
}

int Vm::HostIndexLocked(uint32_t target) {
  if (auto it = host_index_.find(target); it != host_index_.end())
    return static_cast<int>(it->second);
  if (resolver_) {
    if (HostFn fn = resolver_(target)) {
      RegisterHostFunctionLocked(target, fn);
      return static_cast<int>(host_index_[target]);
    }
  }
  if (options_.native_patterns) {
    if (const auto* p = matcher_.Match(base_, target)) {
      RegisterHostFunctionLocked(target, p->fn);
      ++stats_.native_hooks;
      return static_cast<int>(host_index_[target]);
    }
  }
  return -1;
}

VmInsn* Vm::Allocate(size_t count) {
  if (arena_used_ + count > kArenaInsns) {
    // shortcut: no eviction, a full arena stops the process; add flush-on-entry if this hits.
    std::fprintf(stderr, "rexppc-vm: translation arena full\n");
    std::abort();
  }
  VmInsn* p = arena_ + arena_used_;
  arena_used_ += count;
  return p;
}

const VmInsn* Vm::LookupLocked(uint32_t pc) {
  auto it = entries_.find(pc);
  if (it != entries_.end())
    return it->second;
  return Translate(pc);
}

const VmInsn* Vm::Lookup(uint32_t pc) {
  std::lock_guard lock(mutex_);
  return LookupLocked(pc);
}

const VmInsn* Vm::LookupLink(uint32_t pc) {
  std::lock_guard lock(mutex_);
  ++stats_.links;
  return LookupLocked(pc);
}

const VmInsn* Vm::LookupIndirect(uint32_t pc) {
  std::lock_guard lock(mutex_);
  ++stats_.indirect_lookups;
  return LookupLocked(pc);
}

void Vm::OnFault(uint32_t pc, uint32_t word) {
  t_fault = {pc, word, true};
  std::lock_guard lock(mutex_);
  auto [it, added] = faults_.try_emplace(pc, VmFault{pc, word, 0});
  ++it->second.hits;
  if (added && options_.log_faults) {
    std::fprintf(stderr,
                 "[ppc-vm] unimplemented opcode 0x%08X (primary %u, xo %u) at guest PC 0x%08X\n",
                 word, word >> 26, (word >> 1) & 0x3FF, pc);
  }
}

uint32_t Vm::fault_pc() {
  return t_fault.pc;
}

uint32_t Vm::fault_word() {
  return t_fault.word;
}

VmStats Vm::stats() const {
  std::lock_guard lock(mutex_);
  return stats_;
}

std::vector<uint32_t> Vm::EntryPcs() const {
  std::lock_guard lock(mutex_);
  std::vector<uint32_t> pcs;
  pcs.reserve(entries_.size());
  for (const auto& [pc, insn] : entries_)
    pcs.push_back(pc);
  std::ranges::sort(pcs);
  return pcs;
}

std::vector<VmFault> Vm::Faults() const {
  std::lock_guard lock(mutex_);
  std::vector<VmFault> out;
  for (const auto& [pc, f] : faults_)
    out.push_back(f);
  std::ranges::sort(out, {}, &VmFault::pc);
  return out;
}

bool Vm::CanLower(uint32_t word) {
  Lowered l;
  std::vector<Lowered> extra;
  return LowerOne(word, 0x1000, l, extra, [](uint32_t) { return -1; }, kFwdUnknown, kFwdUnknown);
}

bool Vm::Call(PPCContext& ctx, uint8_t* base, uint32_t pc) {
  const ThreadFault outer = t_fault;
  t_fault.faulted = false;
  const uint64_t saved_lr = ctx.lr;
  const VmInsn* entry;
  {
    std::lock_guard lock(mutex_);
    base_ = base;
    entry = LookupLocked(pc);
  }
  ctx.lr = kVmExitAddress;
  static const std::atomic<bool> kNeverStop{false};
  VmThread th(ctx.stop_requested ? ctx.stop_requested : &kNeverStop);
  entry->fn(&ctx, base, entry, 0, &th, 0.0);
  ctx.lr = saved_lr;
  if (ctx.stop_requested && ctx.stop_requested->load(std::memory_order_acquire)) {
    t_fault = outer;
    throw rex::ThreadStop{};
  }
  const bool ok = !t_fault.faulted;
  if (ok)
    t_fault = outer;  // a nested call that succeeded leaves the caller's fault state alone
  return ok;
}

const VmInsn* Vm::Translate(uint32_t start) {
  auto host_index = [this](uint32_t target) { return HostIndexLocked(target); };

  if (const int idx = host_index(start); idx >= 0) {
    VmInsn* p = Allocate(1);
    *p = Make(&HostThunk, 0, 0, 0, 0, static_cast<uint32_t>(idx));
    entries_[start] = p;
    ++stats_.regions;
    ++stats_.vm_insns;
    return p;
  }

  std::vector<uint32_t> words;
  for (uint32_t pc = start; words.size() < options_.max_region; pc += 4) {
    const uint32_t w = Load<uint32_t>(base_, pc);
    words.push_back(w);
    if (EndsRegion(w))
      break;
  }
  const size_t n = words.size();
  const uint32_t end = start + static_cast<uint32_t>(4 * n);

  // Instructions something branches or returns to cannot be the tail of a fused pair.
  std::vector<bool> is_branch_target(n + 1, false);
  std::vector<bool> is_target(n + 1, false);
  std::vector<bool> in_loop(n, false);
  for (size_t i = 0; i < n; ++i) {
    uint32_t t;
    const uint32_t pc = start + static_cast<uint32_t>(4 * i);
    if (BranchTarget(words[i], pc, t) && t >= start && t < end) {
      const size_t ti = (t - start) / 4;
      is_branch_target[ti] = true;
      is_target[ti] = true;
      if (t <= pc) {
        for (size_t u = ti; u <= i; ++u)
          in_loop[u] = true;
      }
    }
    if (LinksReturn(words[i]))
      is_target[i + 1] = true;
  }
  // Counting needs a Count at every block start: the region entry, branch targets, and the
  // instruction after any branch.
  std::vector<bool> leader = is_target;
  if (options_.count_insns) {
    leader[0] = true;
    for (size_t i = 0; i < n; ++i)
      if (Op(words[i]) == 16 || Op(words[i]) == 18 || Op(words[i]) == 19)
        leader[i + 1] = true;
  }

  std::vector<Lowered> out;
  std::vector<int> guest_to_vm(n + 1, -1);
  std::vector<bool> inlined_ret(n + 1, false);
  std::vector<Lowered> extra;
  const std::function<int(uint32_t)> host_fn = host_index;
  bool ended = false;
  // The GPR slot fwd holds on entry to the next record. Anything can jump to a branch target or
  // return point, so fwd is unknown there.
  int fwd = kFwdUnknown, ffwd = kFwdUnknown;
  for (size_t i = 0; i < n; ++i) {
    const uint32_t pc = start + static_cast<uint32_t>(4 * i);
    guest_to_vm[i] = static_cast<int>(out.size());
    if (is_branch_target[i] || (is_target[i] && !inlined_ret[i]))
      fwd = ffwd = kFwdUnknown;
    if (options_.count_insns && leader[i]) {
      size_t len = 1;
      while (i + len < n && !leader[i + len])
        ++len;
      Lowered c;
      c.insn = Make(&Count, 0, 0, 0, 0, static_cast<uint32_t>(len));
      out.push_back(c);
    }
    // Small pure-leaf bl inlining inside loops: when a looped bl targets a short leaf function
    // (<= 16 insns, ending in blr, no nested calls/traps/mtlr/backward branches, not a host hook),
    // set LR and inline its fused body directly so bl/blr dispatch and return-stack traffic vanish.
    if (options_.fuse && !options_.count_insns && in_loop[i] && Op(words[i]) == 18 &&
        !(words[i] & 2) && (words[i] & 1)) {
      int32_t li = static_cast<int32_t>(words[i] & 0x03FFFFFC);
      li = (li << 6) >> 6;
      const uint32_t target = pc + li;
      const bool in_region = target >= start && target < end;
      const uint32_t hi_base = start & ~0xFFFFu;
      const bool start_low = start < MMIOBlockBase(MMIOBlock::kGPU);
      const bool safe_nearby =
          !IsMmio(target) && (target < MMIOBlockBase(MMIOBlock::kGPU)) == start_low &&
          (start_low
               ? (target >= 0x1000u && target <= MMIOBlockBase(MMIOBlock::kGPU) - 64u &&
                  std::abs(static_cast<int64_t>(target) - static_cast<int64_t>(start)) <= 0x8000)
               : (target >= hi_base && target <= hi_base + 0x10000u - 64u));
      if ((in_region || safe_nearby) && host_index(target) < 0) {
        constexpr size_t kMaxLeaf = 16;
        std::vector<uint32_t> lw;
        bool valid_leaf = false;
        for (size_t k = 0; k <= kMaxLeaf; ++k) {
          const uint32_t lpc = target + static_cast<uint32_t>(4 * k);
          if (!in_region && start_low && lpc >= MMIOBlockBase(MMIOBlock::kGPU))
            break;
          const uint32_t wk =
              (lpc >= start && lpc < end) ? words[(lpc - start) / 4] : Load<uint32_t>(base_, lpc);
          if (wk == 0x4E800020u) {  // blr
            valid_leaf = true;
            break;
          }
          if (k == kMaxLeaf)
            break;
          if (LinksReturn(wk) || Op(wk) == 17 || Op(wk) == 2 || Op(wk) == 3 ||
              (Op(wk) == 31 && (Xo10(wk) == 4 || Xo10(wk) == 68)) ||
              (Op(wk) == 31 && Xo10(wk) == 467 && (RA(wk) | (RB(wk) << 5)) == 8) ||
              (Op(wk) == 19 && (Xo10(wk) == 16 || Xo10(wk) == 528)) ||
              ((Op(wk) == 16 || Op(wk) == 18) && (wk & 2)) || !CanLower(wk)) {
            break;
          }
          lw.push_back(wk);
        }
        const size_t m = lw.size();
        const uint32_t leaf_end = target + static_cast<uint32_t>(4 * m);
        std::vector<bool> leaf_target(m + 1, false);
        if (valid_leaf) {
          for (size_t k = 0; k < m; ++k) {
            uint32_t bt = 0;
            const uint32_t lpc = target + static_cast<uint32_t>(4 * k);
            if (BranchTarget(lw[k], lpc, bt)) {
              if (bt <= lpc || bt > leaf_end) {
                valid_leaf = false;
                break;
              }
              leaf_target[(bt - target) / 4] = true;
            }
          }
        }
        if (valid_leaf) {
          // Fuse SetLr into a preceding MrPair when the bl is not a branch target.
          bool fused_lr = false;
          if (!out.empty() && !is_branch_target[i] && !(is_target[i] && !inlined_ret[i])) {
            auto& prev = out.back().insn;
            if (prev.fn == &MrPair<kFwNone>) {
              prev.fn = &MrPairSetLr<kFwNone>;
              prev.imm = pc + 4;
              fused_lr = true;
            } else if (prev.fn == &MrPair<kFwRa>) {
              prev.fn = &MrPairSetLr<kFwRa>;
              prev.imm = pc + 4;
              fused_lr = true;
            } else if (prev.fn == &MrPair<kFwRc>) {
              prev.fn = &MrPairSetLr<kFwRc>;
              prev.imm = pc + 4;
              fused_lr = true;
            }
          }
          if (!fused_lr) {
            Lowered sl;
            sl.insn = Make(&SetLr, 0, 0, 0, 0, pc + 4);
            sl.fwd_out = kFwdKeep;
            sl.ffwd_out = kFwdKeep;
            out.push_back(sl);
          }
          std::vector<Lowered> leaf_out;
          std::vector<int> leaf_to_vm(m + 1, -1);
          for (size_t k = 0; k < m; ++k) {
            const uint32_t lpc = target + static_cast<uint32_t>(4 * k);
            leaf_to_vm[k] = static_cast<int>(leaf_out.size());
            if (leaf_target[k])
              fwd = ffwd = kFwdUnknown;
            Lowered ll, ll2;
            size_t lc = 0;
            if (TryFuseWide(lw, leaf_target, k, lpc, ll, ll2, lc, fwd)) {
              fwd = FwdAfter(fwd, ll.fwd_out);
              ffwd = FwdAfter(ffwd, ll.ffwd_out);
              leaf_out.push_back(ll);
              leaf_out.push_back(ll2);
              stats_.fused += lc - 1;
              k += lc - 1;
              continue;
            }
            ll = Lowered{};
            if (k + 2 < m && !leaf_target[k + 1] && !leaf_target[k + 2] &&
                TryFuse3(lw[k], lw[k + 1], lw[k + 2], lpc, ll, ll2, fwd)) {
              fwd = FwdAfter(fwd, ll.fwd_out);
              leaf_out.push_back(ll);
              leaf_out.push_back(ll2);
              stats_.fused += 2;
              k += 2;
              continue;
            }
            ll = Lowered{};
            if (k + 2 < m && !leaf_target[k + 1] && !leaf_target[k + 2] &&
                TryIfConvert(lw[k], lw[k + 1], lw[k + 2], lpc, ll, fwd)) {
              fwd = FwdAfter(fwd, ll.fwd_out);
              leaf_out.push_back(ll);
              stats_.fused += 2;
              k += 2;
              continue;
            }
            ll = Lowered{};
            if (k + 1 < m && !leaf_target[k + 1] &&
                TryFuse(lw[k], lw[k + 1], lpc, ll, fwd, ffwd)) {
              fwd = FwdAfter(fwd, ll.fwd_out);
              ffwd = FwdAfter(ffwd, ll.ffwd_out);
              leaf_out.push_back(ll);
              ++stats_.fused;
              ++k;
              continue;
            }
            ll = Lowered{};
            extra.clear();
            LowerOne(lw[k], lpc, ll, extra, host_fn, fwd, ffwd);
            fwd = FwdAfter(fwd, ll.fwd_out);
            ffwd = FfwdAfter(ffwd, lw[k], ll);
            leaf_out.push_back(ll);
            for (auto& e : extra) {
              fwd = FwdAfter(fwd, e.fwd_out);
              leaf_out.push_back(e);
            }
          }
          leaf_to_vm[m] = static_cast<int>(leaf_out.size());
          bool has_branch_to_end = false;
          for (size_t k = 0; k < leaf_out.size(); ++k) {
            if (!leaf_out[k].has_target)
              continue;
            const int dest = leaf_to_vm[(leaf_out[k].target - target) / 4];
            if (dest == leaf_to_vm[m])
              has_branch_to_end = true;
            leaf_out[k].insn.imm = static_cast<uint32_t>(dest - static_cast<int>(k));
            leaf_out[k].has_target = false;
          }
          if (has_branch_to_end)
            fwd = ffwd = kFwdUnknown;
          out.insert(out.end(), leaf_out.begin(), leaf_out.end());
          inlined_ret[i + 1] = true;
          ++stats_.fused;
          continue;
        }
      }
    }
    Lowered l, l2, l3, l4;
    size_t consumed = 0;
    if (options_.fuse && !options_.count_insns &&
        TryFuseCountedFpLoop(words, leader, i, pc, l, l2, l3, l4, consumed)) {
      fwd = FwdAfter(fwd, l.fwd_out);
      ffwd = FwdAfter(ffwd, l.ffwd_out);
      out.push_back(l);
      out.push_back(l2);
      out.push_back(l3);
      out.push_back(l4);
      stats_.fused += consumed - 1;
      i += consumed - 1;
      continue;
    }
    l = Lowered{};
    if (options_.fuse && !options_.count_insns &&
        TryFuseCountedStructLoop(words, leader, i, pc, l, l2, l3, consumed)) {
      fwd = FwdAfter(fwd, l.fwd_out);
      ffwd = FwdAfter(ffwd, l.ffwd_out);
      out.push_back(l);
      out.push_back(l2);
      out.push_back(l3);
      stats_.fused += consumed - 1;
      i += consumed - 1;
      continue;
    }
    l = Lowered{};
    if (options_.fuse && !options_.count_insns &&
        TryFuseScanLoop(words, leader, i, pc, l, l2, consumed)) {
      fwd = FwdAfter(fwd, l.fwd_out);
      ffwd = FwdAfter(ffwd, l.ffwd_out);
      out.push_back(l);
      out.push_back(l2);
      stats_.fused += consumed - 1;
      i += consumed - 1;
      continue;
    }
    // Wave 5 counted word-fill & update-copy loops (16-byte single-record native loops).
    if (options_.fuse && !options_.count_insns) {
      const uint32_t w0 = words[i], o0 = Op(w0);
      // A. K consecutive `stw rS, (d0+4k)(rA)` (K=4,2,1) ; addi rA, rA, 4K ; bdnz pc
      if (o0 == 36 && RA(w0) != 0 && RD(w0) != RA(w0)) {
        const uint32_t rs = RD(w0), ra = RA(w0);
        const int32_t d0 = Simm16(w0);
        size_t run = 1;
        while (run < 4 && i + run < n && !leader[i + run]) {
          const uint32_t wk = words[i + run];
          if (Op(wk) != 36 || RD(wk) != rs || RA(wk) != ra ||
              Simm16(wk) != d0 + static_cast<int32_t>(run) * 4)
            break;
          ++run;
        }
        const size_t k = (run == 4) ? 4 : (run == 2) ? 2 : (run == 1) ? 1 : 0;
        if (k && i + k + 1 < n && !leader[i + k] && !leader[i + k + 1]) {
          const uint32_t wa = words[i + k], wb = words[i + k + 1];
          if (Op(wa) == 14 && RD(wa) == ra && RA(wa) == ra &&
              Simm16(wa) == static_cast<int32_t>(k * 4) && Op(wb) == 16 && !(wb & 3) &&
              (RD(wb) & 0x16) == 0x10 &&
              pc + static_cast<uint32_t>(4 * (k + 1)) + Simm16(wb & ~3u) == pc) {
            l = Lowered{};
            const HandlerFn fn = k == 4   ? &CountedWordFillLoop<4>
                                 : k == 2 ? &CountedWordFillLoop<2>
                                          : &CountedWordFillLoop<1>;
            l.insn = Make(fn, GprSlot(rs), GprSlot(ra), 0, 0, static_cast<uint32_t>(d0));
            l.fwd_out = static_cast<int>(GprSlot(ra));
            l.ffwd_out = kFwdKeep;
            fwd = FwdAfter(fwd, l.fwd_out);
            ffwd = FwdAfter(ffwd, l.ffwd_out);
            out.push_back(l);
            stats_.fused += k + 1;
            i += k + 1;
            continue;
          }
        }
      }
      // B. Update-copy loops: lfsu+stfsu+bdnz, lwzu+stwu+bdnz, lhzu+sthu+bdnz, lbzu+stbu+bdnz
      if (i + 2 < n && !leader[i + 1] && !leader[i + 2]) {
        const uint32_t w1 = words[i + 1], w2 = words[i + 2];
        const uint32_t o1 = Op(w1);
        const bool match_fp = (o0 == 49 && o1 == 53);
        const bool match_u32 = (o0 == 33 && o1 == 37);
        const bool match_u16 = (o0 == 41 && o1 == 45);
        const bool match_u8 = (o0 == 35 && o1 == 39);
        if ((match_fp || match_u32 || match_u16 || match_u8) && RD(w0) == RD(w1) && RA(w0) != 0 &&
            RA(w1) != 0 && RA(w0) != RA(w1) &&
            (match_fp || (RD(w0) != RA(w0) && RD(w0) != RA(w1))) && Op(w2) == 16 && !(w2 & 3) &&
            (RD(w2) & 0x16) == 0x10 && pc + 8 + Simm16(w2 & ~3u) == pc) {
          l = Lowered{};
          const HandlerFn fn = match_fp    ? &CountedUpdateCopyLoop<true, uint32_t>
                               : match_u32 ? &CountedUpdateCopyLoop<false, uint32_t>
                               : match_u16 ? &CountedUpdateCopyLoop<false, uint16_t>
                                           : &CountedUpdateCopyLoop<false, uint8_t>;
          l.insn = Make(fn, match_fp ? RD(w0) : GprSlot(RD(w0)), GprSlot(RA(w0)), GprSlot(RA(w1)),
                        0, Uimm16(w0) | (Uimm16(w1) << 16));
          l.fwd_out = match_fp ? kFwdKeep : static_cast<int>(GprSlot(RD(w0)));
          l.ffwd_out = match_fp ? static_cast<int>(RD(w0)) : kFwdKeep;
          fwd = FwdAfter(fwd, l.fwd_out);
          ffwd = FwdAfter(ffwd, l.ffwd_out);
          out.push_back(l);
          stats_.fused += 2;
          i += 2;
          continue;
        }
      }
    }
    // Wave 5 prologue/epilogue, 64-bit register block, and call-prep fusions.
    if (options_.fuse) {
      const uint32_t w0 = words[i], o0 = Op(w0);
      // 1. MSVC __savegprlr_N / __restgprlr_N and contiguous 3..18 std/ld blocks
      if ((o0 == 58 || o0 == 62) && (w0 & 3) == 0 && RA(w0) != 0 && RD(w0) >= 4) {
        const bool store = o0 == 62;
        const uint32_t base_r = RA(w0), first = RD(w0);
        const int32_t d0 = Simm16(w0 & ~3u);
        size_t run = 1;
        while (run < 18 && i + run < n && !leader[i + run] && first + run < 32) {
          const uint32_t wk = words[i + run];
          if (Op(wk) != o0 || (wk & 3) != 0 || RA(wk) != base_r || RD(wk) != first + run ||
              Simm16(wk & ~3u) != d0 + static_cast<int32_t>(run) * 8)
            break;
          ++run;
        }
        // Check __savegprlr_N: 2..18 std rFirst..r31, d0..(r1) ; stw r12, d_lr(r1) ; blr
        if (store && base_r == 1 && first >= 14 && run >= 2 && (d0 & 7) == 0 &&
            (d0 >> 3) >= -1024 && (d0 >> 3) <= 1023 && i + run + 1 < n && !leader[i + run] &&
            !leader[i + run + 1]) {
          const uint32_t w_lr = words[i + run], w_ret = words[i + run + 1];
          const int32_t d_lr = Simm16(w_lr);
          if (Op(w_lr) == 36 && RD(w_lr) == 12 && RA(w_lr) == 1 && (d_lr & 3) == 0 &&
              (d_lr >> 2) >= -1024 && (d_lr >> 2) <= 1023 && w_ret == 0x4E800020u) {
            l = Lowered{};
            l.insn = Make(&SaveGprLrRet, 0, 0, 0, 0,
                          PackMillicodeDesc(first, static_cast<uint32_t>(run), d0, d_lr));
            l.fwd_out = kFwdUnknown;
            l.ffwd_out = kFwdUnknown;
            fwd = ffwd = kFwdUnknown;
            out.push_back(l);
            stats_.fused += run + 1;
            i += run + 1;
            continue;
          }
        }
        // Check __restgprlr_N: 2..18 ld rFirst..r31, d0..(r1) ; lwz r12, d_lr(r1) ; mtlr r12 ; blr
        if (!store && base_r == 1 && first >= 14 && run >= 2 && (d0 & 7) == 0 &&
            (d0 >> 3) >= -1024 && (d0 >> 3) <= 1023 && i + run + 2 < n && !leader[i + run] &&
            !leader[i + run + 1] && !leader[i + run + 2]) {
          const uint32_t w_lr = words[i + run], w_mt = words[i + run + 1],
                         w_ret = words[i + run + 2];
          const int32_t d_lr = Simm16(w_lr);
          if (Op(w_lr) == 32 && RD(w_lr) == 12 && RA(w_lr) == 1 && (d_lr & 3) == 0 &&
              (d_lr >> 2) >= -1024 && (d_lr >> 2) <= 1023 && Op(w_mt) == 31 &&
              Xo10(w_mt) == 467 && RD(w_mt) == 12 && (RA(w_mt) | (RB(w_mt) << 5)) == 8 &&
              w_ret == 0x4E800020u) {
            l = Lowered{};
            l.insn = Make(&RestGprLrRet, 0, 0, 0, 0,
                          PackMillicodeDesc(first, static_cast<uint32_t>(run), d0, d_lr));
            l.fwd_out = kFwdUnknown;
            l.ffwd_out = kFwdUnknown;
            fwd = ffwd = kFwdUnknown;
            out.push_back(l);
            stats_.fused += run + 2;
            i += run + 2;
            continue;
          }
        }
        // General contiguous 3..18 std/ld block off one base (ensure base not overwritten mid-load)
        if (!store && base_r >= first && base_r < first + run - 1)
          run = base_r - first;
        if (run >= 3) {
          l = Lowered{};
          l.insn = Make(nullptr, first, GprSlot(base_r), static_cast<uint32_t>(run), 0,
                        static_cast<uint32_t>(d0));
          l.insn.fn = PickFwd<kFwRa>(fwd, l.insn, [store](auto W) -> HandlerFn {
            return store ? &DwordBlock<true, W.value> : &DwordBlock<false, W.value>;
          });
          l.fwd_out = store ? kFwdKeep : static_cast<int>(first + run - 1);
          l.ffwd_out = kFwdKeep;
          fwd = FwdAfter(fwd, l.fwd_out);
          ffwd = FwdAfter(ffwd, l.ffwd_out);
          out.push_back(l);
          stats_.fused += run - 1;
          i += run - 1;
          continue;
        }
      }
      // 2. Inline prologue: mflr rX ; stw rX, d1(r1) ; stwu r1, d2(r1)
      if (i + 2 < n && !leader[i + 1] && !leader[i + 2] && o0 == 31 && Xo10(w0) == 339 &&
          (RA(w0) | (RB(w0) << 5)) == 8 && RD(w0) != 1) {
        const uint32_t rx = RD(w0), w1 = words[i + 1], w2 = words[i + 2];
        if (Op(w1) == 36 && RD(w1) == rx && RA(w1) == 1 && Op(w2) == 37 && RD(w2) == 1 &&
            RA(w2) == 1) {
          l = Lowered{};
          l.insn = Make(&MflrStwStwu<>, GprSlot(rx), 0, 0, 0, Uimm16(w1) | (Uimm16(w2) << 16));
          l.fwd_out = kFwdUnknown;
          l.ffwd_out = kFwdKeep;
          fwd = FwdAfter(fwd, l.fwd_out);
          out.push_back(l);
          stats_.fused += 2;
          i += 2;
          continue;
        }
      }
      // 3. Inline epilogue: [addi r1,r1,frame ;] lwz rX,d(r1) ; mtlr rX ; blr
      if (i + 3 < n && !leader[i + 1] && !leader[i + 2] && !leader[i + 3] && o0 == 14 &&
          RD(w0) == 1 && RA(w0) == 1) {
        const uint32_t w1 = words[i + 1], w2 = words[i + 2], w3 = words[i + 3];
        if (Op(w1) == 32 && RA(w1) == 1 && RD(w1) != 1 && Op(w2) == 31 && Xo10(w2) == 467 &&
            RD(w2) == RD(w1) && (RA(w2) | (RB(w2) << 5)) == 8 && w3 == 0x4E800020u) {
          l = Lowered{};
          l.insn = Make(&EpilogueLwzMtlrBlr<true>, GprSlot(RD(w1)), 0, 0, 0,
                        Uimm16(w1) | (Uimm16(w0) << 16));
          l.fwd_out = kFwdUnknown;
          l.ffwd_out = kFwdUnknown;
          fwd = ffwd = kFwdUnknown;
          out.push_back(l);
          stats_.fused += 3;
          i += 3;
          continue;
        }
      }
      if (i + 2 < n && !leader[i + 1] && !leader[i + 2] && o0 == 32 && RA(w0) == 1 && RD(w0) != 1) {
        const uint32_t w1 = words[i + 1], w2 = words[i + 2];
        if (Op(w1) == 31 && Xo10(w1) == 467 && RD(w1) == RD(w0) &&
            (RA(w1) | (RB(w1) << 5)) == 8 && w2 == 0x4E800020u) {
          l = Lowered{};
          l.insn = Make(&EpilogueLwzMtlrBlr<false>, GprSlot(RD(w0)), 0, 0, 0, Uimm16(w0));
          l.fwd_out = kFwdUnknown;
          l.ffwd_out = kFwdUnknown;
          fwd = ffwd = kFwdUnknown;
          out.push_back(l);
          stats_.fused += 2;
          i += 2;
          continue;
        }
      }
      // 4. Call-prep fusion into CallDirect's 4 unused register bytes:
      //    mflr rD ; bl target   |   mr ; mr ; bl target   |   mr ; bl target
      const auto is_mr_w = [](uint32_t w, uint32_t& dst, uint32_t& src) {
        if (Op(w) != 31 || Xo10(w) != 444 || RcBit(w) || RD(w) != RB(w))
          return false;
        dst = RA(w);
        src = RD(w);
        return true;
      };
      const auto bl_target = [&](uint32_t w, uint32_t bpc, uint32_t& target) {
        if (Op(w) != 18 || !(w & 1))
          return false;
        int32_t li = static_cast<int32_t>(w & 0x03FFFFFC);
        li = (li << 6) >> 6;
        target = (w & 2) ? static_cast<uint32_t>(li) : bpc + li;
        return true;
      };
      const auto may_leaf_inline = [&](size_t bi, uint32_t target) {
        if (options_.count_insns || !in_loop[bi] || (words[bi] & 2))
          return false;
        const bool in_reg = target >= start && target < end;
        const uint32_t hi_base = start & ~0xFFFFu;
        const bool start_low = start < MMIOBlockBase(MMIOBlock::kGPU);
        const bool nearby =
            !IsMmio(target) && (target < MMIOBlockBase(MMIOBlock::kGPU)) == start_low &&
            (start_low
                 ? (target >= 0x1000u && target <= MMIOBlockBase(MMIOBlock::kGPU) - 64u &&
                    std::abs(static_cast<int64_t>(target) - static_cast<int64_t>(start)) <= 0x8000)
                 : (target >= hi_base && target <= hi_base + 0x10000u - 64u));
        return (in_reg || nearby) && host_index(target) < 0;
      };
      // 4a. mflr rD ; bl target (guest call -> auto-inlines __savegprlr_N on first link!)
      if (i + 1 < n && !leader[i + 1] && o0 == 31 && Xo10(w0) == 339 &&
          (RA(w0) | (RB(w0) << 5)) == 8) {
        uint32_t target = 0;
        if (bl_target(words[i + 1], pc + 4, target) && host_index(target) < 0 &&
            !may_leaf_inline(i + 1, target)) {
          l = Lowered{};
          l.insn = Make(&MflrCallDirect, GprSlot(RD(w0)), 0, 0, 0, pc + 8);
          l.fwd_out = kFwdUnknown;
          l.ffwd_out = kFwdUnknown;
          l2 = Lowered{};
          l2.jump = l2.has_target = true;
          l2.target = target;
          l2.insn = Make(&Jump);
          fwd = ffwd = kFwdUnknown;
          out.push_back(l);
          out.push_back(l2);
          ++stats_.fused;
          ++i;
          continue;
        }
      }
      // 4b. mr ; mr ; bl target
      uint32_t d0 = 0, s0 = 0, d1 = 0, s1 = 0, target = 0;
      if (i + 2 < n && !leader[i + 1] && !leader[i + 2] && is_mr_w(w0, d0, s0) &&
          is_mr_w(words[i + 1], d1, s1) && bl_target(words[i + 2], pc + 8, target) &&
          host_index(target) < 0 && !may_leaf_inline(i + 2, target)) {
        l = Lowered{};
        l.insn = Make(nullptr, GprSlot(d0), GprSlot(s0), GprSlot(d1), GprSlot(s1), pc + 12);
        l.insn.fn = (s1 != d0)
                        ? PickFwd<kFwRa, kFwRc>(
                              fwd, l.insn, [](auto W) -> HandlerFn { return &CallDirectMr2<W.value>; })
                        : PickFwd<kFwRa>(fwd, l.insn,
                                         [](auto W) -> HandlerFn { return &CallDirectMr2<W.value>; });
        l.fwd_out = kFwdUnknown;
        l.ffwd_out = kFwdUnknown;
        l2 = Lowered{};
        l2.jump = l2.has_target = true;
        l2.target = target;
        l2.insn = Make(&Jump);
        fwd = ffwd = kFwdUnknown;
        out.push_back(l);
        out.push_back(l2);
        stats_.fused += 2;
        i += 2;
        continue;
      }
      // 4c. mr ; bl target (guest or host!)
      if (i + 1 < n && !leader[i + 1] && is_mr_w(w0, d0, s0) &&
          bl_target(words[i + 1], pc + 4, target) && !may_leaf_inline(i + 1, target)) {
        const int hidx = host_index(target);
        if (hidx >= 0) {
          l = Lowered{};
          l.insn = MakePacked(nullptr, GprSlot(d0), GprSlot(s0), static_cast<uint32_t>(hidx),
                              pc + 8);
          l.insn.fn = PickFwd<kFwRa>(fwd, l.insn,
                                     [](auto W) -> HandlerFn { return &HostCallMr1<W.value>; });
          l.fwd_out = kFwdUnknown;
          l.ffwd_out = kFwdUnknown;
          fwd = ffwd = kFwdUnknown;
          out.push_back(l);
          ++stats_.fused;
          ++i;
          continue;
        }
        l = Lowered{};
        l.insn = Make(nullptr, GprSlot(d0), GprSlot(s0), 0, 0, pc + 8);
        l.insn.fn = PickFwd<kFwRa>(fwd, l.insn,
                                   [](auto W) -> HandlerFn { return &CallDirectMr1<W.value>; });
        l.fwd_out = kFwdUnknown;
        l.ffwd_out = kFwdUnknown;
        l2 = Lowered{};
        l2.jump = l2.has_target = true;
        l2.target = target;
        l2.insn = Make(&Jump);
        fwd = ffwd = kFwdUnknown;
        out.push_back(l);
        out.push_back(l2);
        ++stats_.fused;
        ++i;
        continue;
      }
    }
    if (options_.fuse && IsNoOp(words[i])) {
      // Delay loop: no-ops ; bdnz back to the first. Only CTR changes, so one record drains it.
      size_t k = i;
      while (k < n && IsNoOp(words[k]) && (k == i || !leader[k]))
        ++k;
      const uint32_t bw = k < n ? words[k] : 0;
      if (!options_.count_insns && k < n && !leader[k] && Op(bw) == 16 && !(bw & 3) &&
          (((bw >> 21) & 0x14) == 0x10) && !((bw >> 21) & 0x02) &&
          pc + 4 * (k - i) + Simm16(bw & ~3u) == pc) {
        l = Lowered{};
        l.insn = Make(&CtrDrainLoop);
        l.fwd_out = kFwdKeep;
        l.ffwd_out = kFwdKeep;
        out.push_back(l);
        stats_.fused += k - i;
        i = k;
        continue;
      }
      // A nop nothing branches to is scheduling filler: it emits nothing.
      if (words[i] == 0x60000000u && !leader[i])
        continue;
    }
    // x ; nop ; bc  (e.g. addic. ; nop ; bf): drop the nop and fuse the pair around it, with the
    // bc displacement rebased by the 4 bytes the nop took.
    if (options_.fuse && i + 2 < n && words[i + 1] == 0x60000000u && !leader[i + 1] &&
        !leader[i + 2] && Op(words[i + 2]) == 16 && !(words[i + 2] & 3) &&
        Simm16(words[i + 2] & ~3u) <= 0x7FF8) {
      const uint32_t bc = words[i + 2];
      const uint32_t rebased = (bc & 0xFFFF0003u) | ((bc + 4) & 0xFFFCu);
      l = Lowered{};
      if (TryFuse(words[i], rebased, pc, l, fwd, ffwd)) {
        fwd = FwdAfter(fwd, l.fwd_out);
        ffwd = FwdAfter(ffwd, l.ffwd_out);
        out.push_back(l);
        stats_.fused += 2;
        i += 2;
        continue;
      }
    }
    l = Lowered{};
    if (options_.fuse && TryFuseWide(words, leader, i, pc, l, l2, consumed, fwd)) {
      fwd = FwdAfter(fwd, l.fwd_out);
      ffwd = FwdAfter(ffwd, l.ffwd_out);
      out.push_back(l);
      out.push_back(l2);
      stats_.fused += consumed - 1;
      i += consumed - 1;
      continue;
    }
    // Single-record contiguous FP load/store block (N=6,4,3 lfs/lfd/stfs/stfd off one base).
    if (options_.fuse) {
      const uint32_t w0 = words[i], o0 = Op(w0);
      if ((o0 == 48 || o0 == 50 || o0 == 52 || o0 == 54) && RA(w0) != 0) {
        const bool single = (o0 == 48 || o0 == 52);
        const bool store = (o0 == 52 || o0 == 54);
        const int32_t stride = single ? 4 : 8;
        const uint32_t base_r = RA(w0), f0 = RD(w0);
        const int32_t d0 = Simm16(w0);
        size_t run = 1;
        while (run < 6 && i + run < n && !leader[i + run] && f0 + run < 32) {
          const uint32_t wk = words[i + run];
          if (Op(wk) != o0 || RA(wk) != base_r || RD(wk) != f0 + run ||
              Simm16(wk) != d0 + static_cast<int32_t>(run) * stride)
            break;
          ++run;
        }
        const size_t use = run >= 6 ? 6 : run >= 4 ? 4 : run >= 3 ? 3 : 0;
        if (use) {
          l = Lowered{};
          l.insn = Make(nullptr, f0, GprSlot(base_r), static_cast<uint32_t>(use), 0,
                        static_cast<uint32_t>(d0));
          l.insn.fn = PickFwd<kFwRa>(fwd, l.insn, [&](auto W) -> HandlerFn {
            constexpr unsigned V = W.value;
            if (single) {
              if (store)
                return use == 6   ? &FpBlock<true, true, 6, V>
                       : use == 4 ? &FpBlock<true, true, 4, V>
                                  : &FpBlock<true, true, 3, V>;
              return use == 6   ? &FpBlock<true, false, 6, V>
                     : use == 4 ? &FpBlock<true, false, 4, V>
                                : &FpBlock<true, false, 3, V>;
            }
            if (store)
              return use == 6   ? &FpBlock<false, true, 6, V>
                     : use == 4 ? &FpBlock<false, true, 4, V>
                                : &FpBlock<false, true, 3, V>;
            return use == 6   ? &FpBlock<false, false, 6, V>
                   : use == 4 ? &FpBlock<false, false, 4, V>
                              : &FpBlock<false, false, 3, V>;
          });
          l.fwd_out = kFwdKeep;
          l.ffwd_out = store ? kFwdKeep : static_cast<int>(f0 + use - 1);
          fwd = FwdAfter(fwd, l.fwd_out);
          ffwd = FwdAfter(ffwd, l.ffwd_out);
          out.push_back(l);
          stats_.fused += use - 1;
          i += use - 1;
          continue;
        }
      }
    }
    l = Lowered{};
    if (options_.fuse && i + 2 < n && !leader[i + 1] && !leader[i + 2] &&
        TryFuse3(words[i], words[i + 1], words[i + 2], pc, l, l2, fwd)) {
      fwd = FwdAfter(fwd, l.fwd_out);
      out.push_back(l);
      out.push_back(l2);
      stats_.fused += 2;
      i += 2;
      continue;
    }
    l = Lowered{};
    if (options_.fuse && i + 2 < n && !leader[i + 1] && !leader[i + 2] &&
        TryIfConvert(words[i], words[i + 1], words[i + 2], pc, l, fwd)) {
      fwd = FwdAfter(fwd, l.fwd_out);
      out.push_back(l);
      stats_.fused += 2;
      i += 2;
      continue;
    }
    l = Lowered{};
    if (options_.fuse && i + 1 < n && !leader[i + 1] &&
        TryFuse(words[i], words[i + 1], pc, l, fwd, ffwd)) {
      fwd = FwdAfter(fwd, l.fwd_out);
      ffwd = FwdAfter(ffwd, l.ffwd_out);
      out.push_back(l);
      ++stats_.fused;
      ++i;
      continue;
    }
    // Two adjacent vector ops of the VecPair set, VMX or VMX128 alike, in one record.
    if (options_.fuse && i + 1 < n && !leader[i + 1] && MayBeVecKind(words[i]) &&
        MayBeVecKind(words[i + 1])) {
      Lowered v0, v1;
      std::vector<Lowered> e0, e1;
      uint32_t f0 = 0, f1 = 0;
      int k0 = -1, k1 = -1;
      if (LowerOne(words[i], pc, v0, e0, host_fn, fwd, ffwd) && e0.empty() && !v0.has_target &&
          (k0 = VecKindOf(v0.insn, f0)) >= 0 &&
          LowerOne(words[i + 1], pc + 4, v1, e1, host_fn, fwd, ffwd) && e1.empty() &&
          !v1.has_target && (k1 = VecKindOf(v1.insn, f1)) >= 0) {
        l = Lowered{};
        l.insn = Make(kVecPairs[static_cast<size_t>(k0) * static_cast<size_t>(VK::kCount) +
                                static_cast<size_t>(k1)],
                      f0 & 0xFF, (f0 >> 8) & 0xFF, (f0 >> 16) & 0xFF, f0 >> 24, f1);
        l.fwd_out = kFwdKeep;
        l.ffwd_out = kFwdKeep;
        out.push_back(l);
        ++stats_.fused;
        ++i;
        continue;
      }
    }
    l = Lowered{};  // a TryFuse that failed may have written defaults
    // Loop rotation: b back to a header that fuses to compare and branch (optionally after a
    // load) becomes a copy of the header with the branch sense inverted, taken into the body,
    // then a jump to where the header exits. One dispatch less per iteration.
    if (options_.fuse && !options_.count_insns && Op(words[i]) == 18 && !(words[i] & 3)) {
      int32_t li = static_cast<int32_t>(words[i] & 0x03FFFFFC);
      li = (li << 6) >> 6;
      const uint32_t t = pc + li;
      const size_t h = (t - start) / 4;
      if (t >= start && t < pc && h + 2 < n && !leader[h + 1] && !leader[h + 2]) {
        const auto rotate = [](uint32_t bc, uint32_t to_body) {
          return ((bc ^ (1u << 24)) & 0xFFFF0003) | to_body;  // flip BO's sense bit, new BD
        };
        const uint32_t bc3 = words[h + 2], bc2 = words[h + 1];
        Lowered r, r2;
        if (TryFuse3(words[h], words[h + 1], rotate(bc3, 4), t, r, r2, fwd)) {
          Lowered exit;
          exit.jump = exit.has_target = true;
          exit.target = t + 8 + Simm16(bc3 & ~3u);
          exit.insn = Make(&Jump);
          out.push_back(r);
          out.push_back(r2);
          out.push_back(exit);
          ++stats_.fused;
          continue;
        }
        r = Lowered{};
        if (Op(bc2) == 16 && TryFuse(words[h], rotate(bc2, 4), t, r, fwd, ffwd) && r.has_target &&
            r.target == t + 8) {
          Lowered exit;
          exit.jump = exit.has_target = true;
          exit.target = t + 4 + Simm16(bc2 & ~3u);
          exit.insn = Make(&Jump);
          out.push_back(r);
          out.push_back(exit);
          ++stats_.fused;
          continue;
        }
      }
    }
    l = Lowered{};
    extra.clear();
    if (!LowerOne(words[i], pc, l, extra, host_fn, fwd, ffwd)) {
      l = Lowered{};
      l.insn = Make(&Fault, 0, 0, 0, 0, pc);
      out.push_back(l);
      ended = true;
      break;
    }
    fwd = FwdAfter(fwd, l.fwd_out);
    ffwd = FfwdAfter(ffwd, words[i], l);
    out.push_back(l);
    for (auto& e : extra) {
      fwd = FwdAfter(fwd, e.fwd_out);
      out.push_back(e);
    }
  }
  if (!ended && !EndsRegion(words[n - 1])) {
    Lowered tail;
    tail.jump = tail.has_target = true;
    tail.target = end;
    tail.insn = Make(&Jump);
    out.push_back(tail);
  }

  // Resolve targets: inside the region to a relative jump, outside it through a shared stub.
  std::unordered_map<uint32_t, int> stubs;
  const size_t body = out.size();
  for (size_t i = 0; i < body; ++i) {
    Lowered& l = out[i];
    if (!l.has_target)
      continue;
    int dest = -1;
    if (l.target >= start && l.target < end && guest_to_vm[(l.target - start) / 4] >= 0)
      dest = guest_to_vm[(l.target - start) / 4];
    if (dest < 0 && l.jump) {
      if (i > 0) {
        auto& fn = out[i - 1].insn.fn;
        if (fn == &CallDirect)
          fn = &CallDirectStub;
        else if (fn == &MflrCallDirect)
          fn = &MflrCallDirectStub;
        else if (fn == &CallDirectMr1<kFwNone>)
          fn = &CallDirectMr1Stub<kFwNone>;
        else if (fn == &CallDirectMr1<kFwRa>)
          fn = &CallDirectMr1Stub<kFwRa>;
        else if (fn == &CallDirectMr2<kFwNone>)
          fn = &CallDirectMr2Stub<kFwNone>;
        else if (fn == &CallDirectMr2<kFwRa>)
          fn = &CallDirectMr2Stub<kFwRa>;
        else if (fn == &CallDirectMr2<kFwRc>)
          fn = &CallDirectMr2Stub<kFwRc>;
      }
      l.insn = MakeStub(l.target);
      continue;
    }
    if (dest < 0) {
      auto [it, added] = stubs.try_emplace(l.target, static_cast<int>(out.size()));
      if (added) {
        Lowered s;
        s.insn = MakeStub(l.target);
        out.push_back(s);
      }
      dest = it->second;
    }
    out[i].insn.imm = static_cast<uint32_t>(dest - static_cast<int>(i));
  }

  VmInsn* p = Allocate(out.size());
  for (size_t i = 0; i < out.size(); ++i)
    p[i] = out[i].insn;
  entries_[start] = p;
  for (size_t i = 0; i < n; ++i) {
    if ((is_branch_target[i + 1] || (is_target[i + 1] && !inlined_ret[i + 1])) && i + 1 < n &&
        guest_to_vm[i + 1] >= 0) {
      entries_.try_emplace(start + static_cast<uint32_t>(4 * (i + 1)), p + guest_to_vm[i + 1]);
    }
  }
  ++stats_.regions;
  stats_.guest_insns += n;
  stats_.vm_insns += out.size();
  return p;
}

}  // namespace rex::ppc::vm
