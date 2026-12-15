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
  static constexpr uint32_t kRet = 32;
  struct Ret {
    uint32_t pc;
    const VmInsn* ip;
  };
  uint32_t top = 0;
  Ret ret[kRet];

  VmThread() { std::memset(static_cast<void*>(ret), 0xFF, sizeof(ret)); }  // pc ~0 never matches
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
#define VM_BRANCH(t)                                \
  if ((t) <= ip && StopRequested(ctx)) [[unlikely]] \
    return;                                         \
  VM_GOTO(t)

VM_INLINE bool StopRequested(const PPCContext* ctx) {
  const std::atomic<bool>* stop = ctx->stop_requested;
  return stop && stop->load(std::memory_order_relaxed);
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

/** Addresses below the register blocks and the 0xE0000000 view map straight to base + ea. */
VM_INLINE bool IsPlain(uint32_t ea) {
  return ea < MMIOBlockBase(MMIOBlock::kGPU);
}
static_assert(MMIOBlockBase(MMIOBlock::kGPU) < MMIOBlockBase(MMIOBlock::kAPU));
static_assert(rex::memory::detail::PhysicalHostOffset(MMIOBlockBase(MMIOBlock::kGPU) - 1) == 0);

template <typename T>
VM_INLINE T Load(uint8_t* base, uint32_t ea) {
  T v;
  if (IsPlain(ea)) [[likely]] {
    std::memcpy(&v, base + ea, sizeof(T));
  } else {
    if (IsMmio(ea)) [[unlikely]]
      return MmioLoad<T>(ea);
    std::memcpy(&v, Host(base, ea), sizeof(T));
  }
  if constexpr (sizeof(T) > 1)
    v = std::byteswap(v);
  return v;
}
template <typename T>
VM_INLINE void Store(uint8_t* base, uint32_t ea, T v) {
  if constexpr (sizeof(T) > 1)
    v = std::byteswap(v);
  if (IsPlain(ea)) [[likely]] {
    std::memcpy(base + ea, &v, sizeof(T));
    return;
  }
  if (IsMmio(ea)) [[unlikely]] {
    if constexpr (sizeof(T) > 1)
      v = std::byteswap(v);
    return MmioStore<T>(ea, v);
  }
  std::memcpy(Host(base, ea), &v, sizeof(T));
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
  std::atomic_ref<uint64_t> slot(vm->return_cache_[(pc >> 2) & (Vm::kReturnCacheSize - 1)]);
  const uint64_t e = slot.load(std::memory_order_relaxed);
  if (static_cast<uint32_t>(e >> 32) == pc && static_cast<uint32_t>(e)) [[likely]] {
    return ArenaBase(ip) + static_cast<uint32_t>(e);
  }
  const VmInsn* t = vm->LookupIndirect(pc);
  slot.store(uint64_t{pc} << 32 | static_cast<uint32_t>(t - ArenaBase(ip)),
             std::memory_order_relaxed);
  return t;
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

/**
 * Leaves the region for the guest pc in the register bytes, then links itself into a direct Jump.
 * imm is 0 until linked, so a thread that sees the new fn before the new imm jumps to itself and
 * reloads both, instead of jumping to a stale offset.
 */
VM_HANDLER(ExitStub) {
  Vm* vm = Owner(ip);
  const VmInsn* t = vm->LookupLink(StubTarget(ip));
  auto* self = const_cast<VmInsn*>(ip);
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

/** bl to guest code, followed by the Jump to the callee; the return point is the VmInsn after it.
 */
VM_HANDLER(SetLr) {
  ctx->lr = ip->imm;
  th->Push(ip->imm, ip + 2);
  VM_NEXT();
}

/** bl to host code: rb|rc host index, imm return address. */
VM_HANDLER(HostCall) {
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

/** bclr and bcctr. ra BI, rb BO, imm return address for the link forms. */
template <Src S, bool Link, bool Cond>
VM_HANDLER(Indirect) {
  if constexpr (Cond) {
    if (!TestBo(ctx, ip->rb, ip->ra)) {
      VM_NEXT();
    }
  }
  const uint32_t target = (S == Src::kLr ? static_cast<uint32_t>(ctx->lr) : ctx->ctr.u32) & ~3u;
  if constexpr (Link) {
    ctx->lr = ip->imm;
    th->Push(ip->imm, ip + 1);
  }
  if (target == kVmExitAddress)
    return;
  const VmInsn* t = nullptr;
  if constexpr (S == Src::kLr && !Link)
    t = th->Pop(target);
  if (!t)
    t = ResolveIndirect(ip, target);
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
  const CmpBits c{lhs<rhs, lhs> rhs, lhs == rhs};
  // lt, gt, eq, so as four bytes, the PPCCRRegister layout.
  const uint32_t field =
      uint32_t{c.lt} | uint32_t{c.gt} << 8 | uint32_t{c.eq} << 16 | uint32_t{ctx->xer.so} << 24;
  std::memcpy(&CR(ctx, ip->rd), &field, sizeof(field));
  return c;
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
template <bool IsStore, bool Ra0>
VM_HANDLER(VecMem) {
  const uint32_t ea = EffectiveAddress<Ea::kX, Ra0, kFwNone>(ctx, ip, fwd) & ~0xFu;
  const auto mask = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(::kVectorMaskL));
  auto* v = reinterpret_cast<simde__m128i*>(V(ctx, ip->rd).u8);
  auto* m = reinterpret_cast<simde__m128i*>(Host(base, ea));
  if constexpr (IsStore)
    simde_mm_store_si128(m, simde_mm_shuffle_epi8(simde_mm_load_si128(v), mask));
  else
    simde_mm_store_si128(v, simde_mm_shuffle_epi8(simde_mm_load_si128(m), mask));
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
    d.s64 = std::isnan(b)     ? INT64_MIN
            : (b >= 0x1p63)   ? LLONG_MAX
            : Op == Fp::kCtid ? simde_mm_cvtsd_si64(simde_mm_load_sd(&b))
                              : simde_mm_cvttsd_si64(simde_mm_load_sd(&b));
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
    d.s64 = std::isnan(b) ? int64_t{INT_MIN}
            : (b >= double(INT_MAX))
                ? INT_MAX
                : (Op == Fp::kCtiwz ? simde_mm_cvttsd_si32(simde_mm_load_sd(&b))
                                    : simde_mm_cvtsd_si32(simde_mm_load_sd(&b)));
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

/** fcmpu/fcmpo: rd CR field. */
template <unsigned W>
VM_HANDLER(Fcmp) {
  ctx->fpscr.DisableFlushMode();
  CR(ctx, ip->rd).Compare(Fpr<W, kFwRa>(ctx, ip, ffwd).f64, Fpr<W, kFwRb>(ctx, ip, ffwd).f64);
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
template <Vec Op>
VM_HANDLER(VecArith) {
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
  SetVi(ctx, ip->rc, Splat<K>(Vi(ctx, ip->rb)));
  if constexpr (Madd)
    SetVf(ctx, ip->rd,
          rex::ppc::simd::MultiplyAdd(Vf(ctx, ip->ra), Vf(ctx, ip->rc), Vf(ctx, ip->rd),
                                      ctx->vscr.nj));
  else
    SetVf(ctx, ip->rd, simde_mm_mul_ps(Vf(ctx, ip->ra), Vf(ctx, ip->rc)));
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

template <VOp K, bool Rc = false>
VM_HANDLER(VecOp) {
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
    if (!IsPlain(ea0) || !IsPlain(ea1)) [[unlikely]]
      [[clang::musttail]] return WordPair<IsStore, W, false>(ctx, base, ip, fwd, th, ffwd);
  }
  if constexpr (IsStore) {
    Store<uint32_t>(base, ea0, R(ctx, ip->rd).u32);
    Store<uint32_t>(base, ea1, R(ctx, ip->rc).u32);
    VM_NEXT();
  } else {
    R(ctx, ip->rd).u64 = Load<uint32_t>(base, ea0);
    const uint64_t v = Load<uint32_t>(base, ea1);
    R(ctx, ip->rc).u64 = v;
    VM_NEXT_FWD(v);
  }
}

/** Two lfs/lfd or two stfs/stfd off one base, laid out as WordPair with FPR numbers. */
template <bool Single, bool IsStore, unsigned W, bool Plain = true>
VM_HANDLER(FpPair) {
  ctx->fpscr.DisableFlushMode();
  const uint32_t a = Gpr<W, kFwRa>(ctx, ip, fwd).u32;
  const uint32_t ea0 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm)});
  const uint32_t ea1 = a + static_cast<uint32_t>(int32_t{static_cast<int16_t>(ip->imm >> 16)});
  if constexpr (Plain) {
    if (!IsPlain(ea0) || !IsPlain(ea1)) [[unlikely]]
      [[clang::musttail]] return FpPair<Single, IsStore, W, false>(ctx, base, ip, fwd, th, ffwd);
  }
  if constexpr (IsStore) {
    if constexpr (Single) {
      Store<uint32_t>(base, ea0, std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rd).f64)));
      Store<uint32_t>(base, ea1, std::bit_cast<uint32_t>(static_cast<float>(F(ctx, ip->rc).f64)));
    } else {
      Store<uint64_t>(base, ea0, F(ctx, ip->rd).u64);
      Store<uint64_t>(base, ea1, F(ctx, ip->rc).u64);
    }
    VM_NEXT();
  } else {
    PPCRegister f0, f1;
    if constexpr (Single) {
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
    if (!IsPlain(ea)) [[unlikely]]
      [[clang::musttail]] return LoadCmpBranch<T, Update, SignedCmp, Bit, Sense, W, false>(
          ctx, base, ip, fwd, th, ffwd);
    T raw;
    std::memcpy(&raw, base + ea, sizeof(T));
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
 * If conversion of cmp(l)w(i) crF ; bc on a bit of crF to pc + 8 ; addi or li rD: the compare,
 * then rD = taken ? rD : rA + simm (0 + simm for li), with no host branch. rd, ra, rb|rc as for
 * Cmp; imm the simm (low half), rD's slot (bits 16-23) and rA's slot (bits 24-31).
 */
template <typename T, bool Imm, unsigned Bit, bool Sense, bool Li, unsigned W>
VM_HANDLER(CmpSkipAddi) {
  const CmpBits c = DoCompare<T, Imm, W>(ctx, ip, fwd);
  const bool taken = (Bit == 0 ? c.lt : Bit == 1 ? c.gt : c.eq) == Sense;
  PPCRegister& d = R(ctx, (ip->imm >> 16) & 0xFF);
  const uint64_t src = Li ? 0 : R(ctx, ip->imm >> 24).u64;
  const uint64_t v =
      taken ? d.u64 : src + static_cast<uint64_t>(int64_t{static_cast<int16_t>(ip->imm)});
  d.u64 = v;
  VM_NEXT_FWD(v);
}

/** fcmpu/fcmpo then bc on a bit of the same field: rd CR field, ra frA, rb frB, imm target. */
template <unsigned Bit, bool Sense, unsigned W>
VM_HANDLER(FcmpBranch) {
  ctx->fpscr.DisableFlushMode();
  PPCCRRegister& cr = CR(ctx, ip->rd);
  cr.Compare(Fpr<W, kFwRa>(ctx, ip, ffwd).f64, Fpr<W, kFwRb>(ctx, ip, ffwd).f64);
  const bool bit = Bit == 0 ? cr.lt : Bit == 1 ? cr.gt : Bit == 2 ? cr.eq : cr.un;
  if (bit == Sense) {
    const VmInsn* t = Rel(ip);
    VM_BRANCH(t);
  }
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
        out.insn = Make(&SetLr, 0, 0, 0, 0, pc + 4);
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
        if (xo == 16)
          fn = always
                   ? (link ? &Indirect<Src::kLr, true, false> : &Indirect<Src::kLr, false, false>)
                   : (link ? &Indirect<Src::kLr, true, true> : &Indirect<Src::kLr, false, true>);
        else
          fn = always
                   ? (link ? &Indirect<Src::kCtr, true, false> : &Indirect<Src::kCtr, false, false>)
                   : (link ? &Indirect<Src::kCtr, true, true> : &Indirect<Src::kCtr, false, true>);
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
bool TryFuse3(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t pc0, Lowered& out, Lowered& op,
              int fwd) {
  // lbz/lbzu/lhz/lhzu/lwz/lwzu rX,d(rA) ; cmpwi/cmplwi crF,rX,imm ; bc BO=12/4 on a bit of crF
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
  VmThread th;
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
  std::vector<bool> is_target(n + 1, false);
  for (size_t i = 0; i < n; ++i) {
    uint32_t t;
    const uint32_t pc = start + static_cast<uint32_t>(4 * i);
    if (BranchTarget(words[i], pc, t) && t >= start && t < end)
      is_target[(t - start) / 4] = true;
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
  std::vector<Lowered> extra;
  const std::function<int(uint32_t)> host_fn = host_index;
  bool ended = false;
  // The GPR slot fwd holds on entry to the next record. Anything can jump to a branch target or
  // return point, so fwd is unknown there.
  int fwd = kFwdUnknown, ffwd = kFwdUnknown;
  for (size_t i = 0; i < n; ++i) {
    const uint32_t pc = start + static_cast<uint32_t>(4 * i);
    guest_to_vm[i] = static_cast<int>(out.size());
    if (is_target[i])
      fwd = ffwd = kFwdUnknown;
    if (options_.count_insns && leader[i]) {
      size_t len = 1;
      while (i + len < n && !leader[i + len])
        ++len;
      Lowered c;
      c.insn = Make(&Count, 0, 0, 0, 0, static_cast<uint32_t>(len));
      out.push_back(c);
    }
    Lowered l, l2;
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
    if (is_target[i + 1] && i + 1 < n && guest_to_vm[i + 1] >= 0) {
      entries_.try_emplace(start + static_cast<uint32_t>(4 * (i + 1)), p + guest_to_vm[i + 1]);
    }
  }
  ++stats_.regions;
  stats_.guest_insns += n;
  stats_.vm_insns += out.size();
  return p;
}

}  // namespace rex::ppc::vm
