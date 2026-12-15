/**
 * @file        tests/unit/ppc/vm/vm_test.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <new>

#include "ppc_asm.h"
#include "vm_test_util.h"

using namespace vmtest;
using rex::ppc::vm::kVmExitAddress;
using rex::ppc::vm::NativePatternMatcher;
using rex::ppc::vm::Vm;
using rex::ppc::vm::VmOptions;

namespace {

constexpr uint32_t kCode = 0x00010000;
constexpr uint32_t kData = 0x00020000;
constexpr uint32_t kHostPc = 0x00030000;

void ResetContext(PPCContext& c) {
  std::memset(static_cast<void*>(&c), 0, sizeof(c));
  new (&c) PPCContext();
  c.lr = kVmExitAddress;
}

void HostAddOne(PPCContext& ctx, uint8_t*) {
  ctx.r30.u64 = ctx.r3.u64 + 1;
}

// Return addresses the AOT twin needs, taken from the assembled guest code.
uint32_t g_after_bl = 0;
uint32_t g_after_bctrl = 0;
uint32_t g_tgt = 0;

void GuestKitchenSink(ppcasm::Asm& a) {
  a.mflr(18);
  a.lis(3, 0x0002);
  a.li(4, -7);
  a.li(5, 3);
  a.li(31, 0x1234);
  // Integer arithmetic and logic.
  a.add(6, 4, 5);
  a.subf(7, 5, 4);
  a.neg(8, 4);
  a.mullw(9, 4, 5);
  a.mulhw(10, 4, 5);
  a.mulhwu(11, 4, 5);
  a.divw(12, 4, 5);
  a.divwu(13, 4, 5);
  a.li(14, 0);
  a.divw(15, 4, 14);
  a.and_(16, 4, 5);
  a.andc(17, 4, 5);
  a.or_(18 + 1, 4, 5);
  a.nor(20, 4, 5);
  a.xor_(21, 4, 5);
  a.slw(22, 4, 5);
  a.srw(23, 4, 5);
  a.sraw(24, 4, 5);
  a.srawi(25, 4, 2);
  a.srawi(26, 4, 0, 1);
  a.extsh(27, 4);
  a.extsb(28, 8);
  a.extsw(29, 4);
  a.cntlzw(30, 5);
  a.rlwinm(31, 4, 5, 28, 3);
  a.rlwimi(31, 4, 8, 16, 23);
  a.add(6, 4, 5, 1);
  a.subf(7, 4, 5, 1);
  a.and_(16, 4, 5, 1);
  a.extsb(28, 4, 1);
  a.addic(6, 4, 10);
  a.addic_(7, 4, 7);
  a.mulli(8, 4, -3);
  a.ori(9, 4, 0xBEEF);
  a.oris(10, 4, 0x12);
  a.xori(11, 4, 7);
  a.andi_(12, 4, 0xF0);
  a.andis_(13, 4, 1);
  a.rldicl(14, 4, 40, 32);
  a.rldicr(15, 4, 3, 60);
  // Compares and the condition register.
  a.cmpw(1, 4, 5);
  a.cmplw(2, 4, 5);
  a.cmpwi(3, 4, -7);
  a.cmplwi(4, 5, 40000);
  a.cmpdi(5, 4, 5);
  a.cror(0, 5, 10);
  a.crxor(2, 2, 2);
  a.crand(3, 4, 5);
  a.crnor(7, 8, 9);
  a.mcrf(6, 1);
  a.mfcr(16);
  a.lis(17, 0x5A5A);
  a.ori(17, 17, 0xA5A5);
  a.mtcrf(0x81, 17);
  a.mtctr(5);
  a.mfctr(19);
  // Memory.
  a.stw(4, 0, 3);
  a.stwu(5, 4, 3);
  a.sth(4, 8, 3);
  a.stb(5, 10, 3);
  a.std_(4, 16, 3);
  a.stwx(9, 3, 5);
  a.stw(4, 0x40, 0);
  a.lwz(20, 0, 3);
  a.lwzu(21, -4, 3);
  a.lhz(22, 12, 3);
  a.lha(23, 12, 3);
  a.lbz(24, 14, 3);
  a.ld(25, 20, 3);
  a.lwzx(26, 3, 5);
  a.lbzx(27, 3, 5);
  a.lwz(29, 0x40, 0);
  // Dependent rotate pairs the fused VM merges.
  a.rlwinm(6, 4, 2, 0, 29);
  a.add(7, 6, 5);
  a.rlwinm(8, 5, 4, 24, 27);
  a.and_(9, 8, 4);
  a.rlwinm(10, 5, 1, 0, 30);
  a.or_(10, 4, 10);
  a.rlwinm(11, 5, 2, 0, 29);
  a.lwzx(13, 11, 3);
  for (uint32_t r : {6u, 7u, 8u, 9u, 10u, 11u, 13u})
    a.stw(r, 0x400 + 4 * static_cast<int32_t>(r), 3);
  // Floating point.
  a.lis(6, 0x3FC0);
  a.stw(6, 0x80, 3);
  a.lis(6, static_cast<int16_t>(0xC020));
  a.stw(6, 0x84, 3);
  a.lis(6, 0x4049);
  a.ori(6, 6, 0x0FDB);
  a.stw(6, 0x88, 3);
  a.lfs(1, 0x80, 3);
  a.lfs(2, 0x84, 3);
  a.lfs(3, 0x88, 3);
  a.fadd(4, 1, 2);
  a.fadds(5, 1, 3);
  a.fsub(6, 1, 3);
  a.fsubs(7, 2, 3);
  a.fmul(8, 1, 3);
  a.fmuls(9, 2, 3);
  a.fdiv(10, 1, 3);
  a.fdivs(11, 3, 2);
  a.fmadd(12, 1, 2, 3);
  a.fmadds(13, 1, 3, 2);
  a.fmsub(14, 1, 2, 3);
  a.fmsubs(15, 3, 2, 1);
  a.fnmsubs(16, 1, 3, 2);
  a.fsel(17, 2, 1, 3);
  a.fsel(18, 1, 2, 3);
  a.fmr(19, 3);
  a.fneg(20, 3);
  a.fabs_(21, 2);
  a.frsp(22, 10);
  a.fctiwz(23, 6);
  a.fcmpu(6, 1, 2);
  a.fcmpu(7, 2, 1);
  a.stfd(10, 0x90, 3);
  a.lfd(24, 0x90, 3);
  a.stfs(12, 0x98, 3);
  a.li(28, 0x100);
  a.stfsx(13, 3, 28);
  // Vectors.
  a.li(6, 0x200);
  a.li(7, 0x210);
  a.li(8, 0x220);
  a.li(9, 0x230);
  a.lvx(1, 3, 6);
  a.lvx(2, 3, 7);
  a.lvx(3, 3, 8);
  a.lvx(4, 3, 9);
  a.vaddfp(5, 1, 2);
  a.vsubfp(6, 1, 2);
  a.vmaddfp(7, 1, 2, 3);
  a.vnmsubfp(8, 1, 2, 3);
  a.vperm(9, 1, 2, 4);
  a.vspltw(10, 3, 2);
  a.vand(11, 1, 2);
  a.vor(12, 1, 2);
  a.vxor(13, 1, 2);
  a.vxor(14, 1, 1);
  a.vaddfp128(40, 1, 2);
  a.vmulfp128(41, 1, 2);
  a.vmaddfp128(42, 1, 2);
  a.vnmsubfp128(43, 1, 2);
  a.vmsum4fp128(44, 1, 2);
  a.vxor128(100, 1, 2);
  a.vor128(101, 40, 41);
  a.vnor128(102, 40, 41);
  a.lvx128(70, 3, 6);
  a.li(10, 0x300);
  a.stvx128(101, 3, 10);
  a.li(11, 0x310);
  a.stvx(7, 3, 11);
  // Branches.
  a.bl("sub");
  g_after_bl = a.pc();
  a.li(13, 5);
  a.mtctr(13);
  a.li(14, 0);
  a.Label("gen");
  a.addi(14, 14, 1);
  a.cmpwi(0, 14, 3);
  a.bc(0, 2, "gen");
  a.li(13, 1);
  a.mtctr(13);
  a.bdz("zero");
  a.li(15, 99);
  a.Label("zero");
  a.lis(16, kCode >> 16);
  a.ori(16, 16, 0);  // patched below with the low half of "tgt"
  const size_t tgt_fix = a.words().size() - 1;
  a.mtctr(16);
  a.bctr();
  a.li(17, 77);
  a.Label("tgt");
  a.lis(16, kHostPc >> 16);
  a.ori(16, 16, kHostPc & 0xFFFF);
  a.mtctr(16);
  a.bctrl();
  g_after_bctrl = a.pc();
  a.mtlr(18);
  a.cmpwi(0, 5, 3);
  a.beqlr(0);
  a.li(31, 0xDEAD);
  a.blr();
  a.Label("sub");
  a.addi(12, 12, 1);
  a.blr();
  a.Patch(tgt_fix, a.Address("tgt") & 0xFFFF);
}

#define LFS(f, off, r)                        \
  temp.u32 = REX_LOAD_U32(ctx.r.u32 + (off)); \
  ctx.f.f64 = f64(temp.f32)
#define VLOAD(v, ra, rb)                                                                           \
  ea = (ctx.ra.u32 + ctx.rb.u32) & ~0xF;                                                           \
  simde_mm_store_si128((simde__m128i*)ctx.v.u8,                                                    \
                       simde_mm_shuffle_epi8(simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR(ea)), \
                                             simde_mm_load_si128((simde__m128i*)kVectorMaskL)))
#define VSTORE(v, ra, rb)                                                                  \
  ea = (ctx.ra.u32 + ctx.rb.u32) & ~0xF;                                                   \
  simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(ea),                                    \
                       simde_mm_shuffle_epi8(simde_mm_load_si128((simde__m128i*)ctx.v.u8), \
                                             simde_mm_load_si128((simde__m128i*)kVectorMaskL)))
#define VF(v) simde_mm_load_ps(ctx.v.f32)
#define VI(v) simde_mm_load_si128((simde__m128i*)ctx.v.u8)
#define SETVF(d, x) simde_mm_store_ps(ctx.d.f32, x)
#define SETVI(d, x) simde_mm_store_si128((simde__m128i*)ctx.d.u8, x)

REX_FUNC(AotSub) {
  ctx.r12.s64 = ctx.r12.s64 + 1;
  return;
}

REX_FUNC(AotKitchenSink) {
  PPCRegister temp{};
  u32 ea{};
  ctx.r18.u64 = ctx.lr;
  ctx.r3.s64 = 131072;
  ctx.r4.s64 = -7;
  ctx.r5.s64 = 3;
  ctx.r31.s64 = 0x1234;
  ctx.r6.u64 = ctx.r4.u64 + ctx.r5.u64;
  ctx.r7.u64 = ctx.r4.u64 - ctx.r5.u64;
  ctx.r8.s64 = static_cast<i64>(-ctx.r4.u64);
  ctx.r9.s64 = static_cast<i64>(ctx.r4.s32) * static_cast<i64>(ctx.r5.s32);
  ctx.r10.s64 = (static_cast<i64>(ctx.r4.s32) * static_cast<i64>(ctx.r5.s32)) >> 32;
  ctx.r11.u64 = (static_cast<u64>(ctx.r4.u32) * static_cast<u64>(ctx.r5.u32)) >> 32;
  ctx.r12.u64 = static_cast<u32>(
      (ctx.r5.s32 && !(ctx.r4.s32 == INT32_MIN && ctx.r5.s32 == -1)) ? ctx.r4.s32 / ctx.r5.s32 : 0);
  ctx.r13.u64 = static_cast<u32>(ctx.r5.u32 ? ctx.r4.u32 / ctx.r5.u32 : 0);
  ctx.r14.s64 = 0;
  ctx.r15.u64 = static_cast<u32>((ctx.r14.s32 && !(ctx.r4.s32 == INT32_MIN && ctx.r14.s32 == -1))
                                     ? ctx.r4.s32 / ctx.r14.s32
                                     : 0);
  ctx.r16.u64 = ctx.r4.u64 & ctx.r5.u64;
  ctx.r17.u64 = ctx.r4.u64 & ~ctx.r5.u64;
  ctx.r19.u64 = ctx.r4.u64 | ctx.r5.u64;
  ctx.r20.u64 = ~(ctx.r4.u64 | ctx.r5.u64);
  ctx.r21.u64 = ctx.r4.u64 ^ ctx.r5.u64;
  ctx.r22.u64 = ctx.r5.u8 & 0x20 ? 0 : (ctx.r4.u32 << (ctx.r5.u8 & 0x3F));
  ctx.r23.u64 = ctx.r5.u8 & 0x20 ? 0 : (ctx.r4.u32 >> (ctx.r5.u8 & 0x3F));
  temp.u32 = ctx.r5.u32 & 0x3F;
  if (temp.u32 > 0x1F)
    temp.u32 = 0x1F;
  ctx.xer.ca = (ctx.r4.s32 < 0) & (((ctx.r4.s32 >> temp.u32) << temp.u32) != ctx.r4.s32);
  ctx.r24.s64 = ctx.r4.s32 >> temp.u32;
  if (ctx.r5.u8 & 0x20)
    ctx.xer.ca = ctx.r4.s32 < 0;
  ctx.xer.ca = (ctx.r4.s32 < 0) & ((ctx.r4.u32 & 0x3) != 0);
  ctx.r25.s64 = ctx.r4.s32 >> 2;
  ctx.xer.ca = 0;
  ctx.r26.s64 = ctx.r4.s32;
  ctx.cr0.Compare<i32>(ctx.r26.s32, 0, ctx.xer);
  ctx.r27.s64 = ctx.r4.s16;
  ctx.r28.s64 = ctx.r8.s8;
  ctx.r29.s64 = ctx.r4.s32;
  ctx.r30.u64 = ctx.r5.u32 == 0 ? 32 : __builtin_clz(ctx.r5.u32);
  ctx.r31.u64 = __builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 5) & 0xFFFFFFFFF000000FULL;
  ctx.r31.u64 = (__builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 8) & 0xFF00) |
                (ctx.r31.u64 & 0xFFFFFFFFFFFF00FFULL);
  ctx.r6.u64 = ctx.r4.u64 + ctx.r5.u64;
  ctx.cr0.Compare<i32>(ctx.r6.s32, 0, ctx.xer);
  ctx.r7.u64 = ctx.r5.u64 - ctx.r4.u64;
  ctx.cr0.Compare<i32>(ctx.r7.s32, 0, ctx.xer);
  ctx.r16.u64 = ctx.r4.u64 & ctx.r5.u64;
  ctx.cr0.Compare<i32>(ctx.r16.s32, 0, ctx.xer);
  ctx.r28.s64 = ctx.r4.s8;
  ctx.cr0.Compare<i32>(ctx.r28.s32, 0, ctx.xer);
  ctx.xer.ca = ctx.r4.u32 > 4294967285u;
  ctx.r6.s64 = ctx.r4.s64 + 10;
  ctx.xer.ca = ctx.r4.u32 > 4294967288u;
  ctx.r7.s64 = ctx.r4.s64 + 7;
  ctx.cr0.Compare<i32>(ctx.r7.s32, 0, ctx.xer);
  ctx.r8.s64 = static_cast<i64>(ctx.r4.u64 * static_cast<u64>(-3));
  ctx.r9.u64 = ctx.r4.u64 | 48879;
  ctx.r10.u64 = ctx.r4.u64 | 1179648;
  ctx.r11.u64 = ctx.r4.u64 ^ 7;
  ctx.r12.u64 = ctx.r4.u64 & 240;
  ctx.cr0.Compare<i32>(ctx.r12.s32, 0, ctx.xer);
  ctx.r13.u64 = ctx.r4.u64 & 65536;
  ctx.cr0.Compare<i32>(ctx.r13.s32, 0, ctx.xer);
  ctx.r14.u64 = __builtin_rotateleft64(ctx.r4.u64, 40) & 0xFFFFFFFFULL;
  ctx.r15.u64 = __builtin_rotateleft64(ctx.r4.u64, 3) & 0xFFFFFFFFFFFFFFF8ULL;
  ctx.cr1.Compare<i32>(ctx.r4.s32, ctx.r5.s32, ctx.xer);
  ctx.cr2.Compare<u32>(ctx.r4.u32, ctx.r5.u32, ctx.xer);
  ctx.cr3.Compare<i32>(ctx.r4.s32, -7, ctx.xer);
  ctx.cr4.Compare<u32>(ctx.r5.u32, 40000, ctx.xer);
  ctx.cr5.Compare<i64>(ctx.r4.s64, 5, ctx.xer);
  ctx.cr0.lt = ctx.cr1.gt | ctx.cr2.eq;
  ctx.cr0.eq = ctx.cr0.eq ^ ctx.cr0.eq;
  ctx.cr0.so = ctx.cr1.lt & ctx.cr1.gt;
  ctx.cr1.so = !(ctx.cr2.lt | ctx.cr2.gt);
  ctx.cr6 = ctx.cr1;
  {
    const PPCCRRegister* crs[] = {&ctx.cr0, &ctx.cr1, &ctx.cr2, &ctx.cr3,
                                  &ctx.cr4, &ctx.cr5, &ctx.cr6, &ctx.cr7};
    ctx.r16.u64 = 0;
    for (u32 i = 0; i < 32; ++i) {
      const PPCCRRegister& f = *crs[i / 4];
      const u8 bits[] = {f.lt, f.gt, f.eq, f.so};
      ctx.r16.u64 |= bits[i % 4] ? (1u << (31 - i)) : 0;
    }
  }
  ctx.r17.s64 = 1515847680;
  ctx.r17.u64 = ctx.r17.u64 | 42405;
  ctx.cr0.lt = (ctx.r17.u32 & 0x80000000) != 0;
  ctx.cr0.gt = (ctx.r17.u32 & 0x40000000) != 0;
  ctx.cr0.eq = (ctx.r17.u32 & 0x20000000) != 0;
  ctx.cr0.so = (ctx.r17.u32 & 0x10000000) != 0;
  ctx.cr7.lt = (ctx.r17.u32 & 0x8) != 0;
  ctx.cr7.gt = (ctx.r17.u32 & 0x4) != 0;
  ctx.cr7.eq = (ctx.r17.u32 & 0x2) != 0;
  ctx.cr7.so = (ctx.r17.u32 & 0x1) != 0;
  ctx.ctr.u64 = ctx.r5.u64;
  ctx.r19.u64 = ctx.ctr.u64;
  REX_STORE_U32(ctx.r3.u32 + 0, ctx.r4.u32);
  ea = 4 + ctx.r3.u32;
  REX_STORE_U32(ea, ctx.r5.u32);
  ctx.r3.u32 = ea;
  REX_STORE_U16(ctx.r3.u32 + 8, ctx.r4.u16);
  REX_STORE_U8(ctx.r3.u32 + 10, ctx.r5.u8);
  REX_STORE_U64(ctx.r3.u32 + 16, ctx.r4.u64);
  REX_STORE_U32(ctx.r3.u32 + ctx.r5.u32, ctx.r9.u32);
  REX_STORE_U32(0x40, ctx.r4.u32);
  ctx.r20.u64 = REX_LOAD_U32(ctx.r3.u32 + 0);
  ea = -4 + ctx.r3.u32;
  ctx.r21.u64 = REX_LOAD_U32(ea);
  ctx.r3.u32 = ea;
  ctx.r22.u64 = REX_LOAD_U16(ctx.r3.u32 + 12);
  ctx.r23.s64 = static_cast<i16>(REX_LOAD_U16(ctx.r3.u32 + 12));
  ctx.r24.u64 = REX_LOAD_U8(ctx.r3.u32 + 14);
  ctx.r25.u64 = REX_LOAD_U64(ctx.r3.u32 + 20);
  ctx.r26.u64 = REX_LOAD_U32(ctx.r3.u32 + ctx.r5.u32);
  ctx.r27.u64 = REX_LOAD_U8(ctx.r3.u32 + ctx.r5.u32);
  ctx.r29.u64 = REX_LOAD_U32(0x40);
  ctx.r6.u64 = __builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 2) & 0xFFFFFFFC;
  ctx.r7.u64 = ctx.r6.u64 + ctx.r5.u64;
  ctx.r8.u64 = __builtin_rotateleft64(ctx.r5.u32 | (ctx.r5.u64 << 32), 4) & 0xF0;
  ctx.r9.u64 = ctx.r8.u64 & ctx.r4.u64;
  ctx.r10.u64 = __builtin_rotateleft64(ctx.r5.u32 | (ctx.r5.u64 << 32), 1) & 0xFFFFFFFE;
  ctx.r10.u64 = ctx.r4.u64 | ctx.r10.u64;
  ctx.r11.u64 = __builtin_rotateleft64(ctx.r5.u32 | (ctx.r5.u64 << 32), 2) & 0xFFFFFFFC;
  ctx.r13.u64 = REX_LOAD_U32(ctx.r11.u32 + ctx.r3.u32);
  REX_STORE_U32(ctx.r3.u32 + 0x418, ctx.r6.u32);
  REX_STORE_U32(ctx.r3.u32 + 0x41C, ctx.r7.u32);
  REX_STORE_U32(ctx.r3.u32 + 0x420, ctx.r8.u32);
  REX_STORE_U32(ctx.r3.u32 + 0x424, ctx.r9.u32);
  REX_STORE_U32(ctx.r3.u32 + 0x428, ctx.r10.u32);
  REX_STORE_U32(ctx.r3.u32 + 0x42C, ctx.r11.u32);
  REX_STORE_U32(ctx.r3.u32 + 0x434, ctx.r13.u32);
  ctx.r6.s64 = 1069547520;
  REX_STORE_U32(ctx.r3.u32 + 0x80, ctx.r6.u32);
  ctx.r6.s64 = -1071644672;
  REX_STORE_U32(ctx.r3.u32 + 0x84, ctx.r6.u32);
  ctx.r6.s64 = 1078525952;
  ctx.r6.u64 = ctx.r6.u64 | 0x0FDB;
  REX_STORE_U32(ctx.r3.u32 + 0x88, ctx.r6.u32);
  ctx.fpscr.DisableFlushMode();
  LFS(f1, 0x80, r3);
  LFS(f2, 0x84, r3);
  LFS(f3, 0x88, r3);
  ctx.f4.f64 = ctx.f1.f64 + ctx.f2.f64;
  ctx.f5.f64 = f64(f32(ctx.f1.f64 + ctx.f3.f64));
  ctx.f6.f64 = ctx.f1.f64 - ctx.f3.f64;
  ctx.f7.f64 = f64(f32(ctx.f2.f64 - ctx.f3.f64));
  ctx.f8.f64 = ctx.f1.f64 * ctx.f3.f64;
  ctx.f9.f64 = f64(f32(ctx.f2.f64 * ctx.f3.f64));
  ctx.f10.f64 = ctx.f1.f64 / ctx.f3.f64;
  ctx.f11.f64 = f64(f32(ctx.f3.f64 / ctx.f2.f64));
  ctx.f12.f64 = std::fma(ctx.f1.f64, ctx.f2.f64, ctx.f3.f64);
  ctx.f13.f64 = f64(f32(std::fma(ctx.f1.f64, ctx.f3.f64, ctx.f2.f64)));
  ctx.f14.f64 = std::fma(ctx.f1.f64, ctx.f2.f64, -ctx.f3.f64);
  ctx.f15.f64 = f64(f32(std::fma(ctx.f3.f64, ctx.f2.f64, -ctx.f1.f64)));
  ctx.f16.f64 = f64(f32(-std::fma(ctx.f1.f64, ctx.f3.f64, -ctx.f2.f64)));
  ctx.f17.f64 = ctx.f2.f64 >= 0.0 ? ctx.f1.f64 : ctx.f3.f64;
  ctx.f18.f64 = ctx.f1.f64 >= 0.0 ? ctx.f2.f64 : ctx.f3.f64;
  ctx.f19.f64 = ctx.f3.f64;
  ctx.f20.u64 = ctx.f3.u64 ^ 0x8000000000000000;
  ctx.f21.u64 = ctx.f2.u64 & ~0x8000000000000000;
  ctx.f22.f64 = f64(f32(ctx.f10.f64));
  ctx.f23.s64 = std::isnan(ctx.f6.f64) ? i64(INT_MIN)
                : (ctx.f6.f64 >= f64(INT_MAX))
                    ? INT_MAX
                    : simde_mm_cvttsd_si32(simde_mm_load_sd(&ctx.f6.f64));
  ctx.cr6.Compare(ctx.f1.f64, ctx.f2.f64);
  ctx.cr7.Compare(ctx.f2.f64, ctx.f1.f64);
  REX_STORE_U64(ctx.r3.u32 + 0x90, ctx.f10.u64);
  ctx.f24.u64 = REX_LOAD_U64(ctx.r3.u32 + 0x90);
  temp.f32 = f32(ctx.f12.f64);
  REX_STORE_U32(ctx.r3.u32 + 0x98, temp.u32);
  ctx.r28.s64 = 0x100;
  temp.f32 = f32(ctx.f13.f64);
  REX_STORE_U32(ctx.r3.u32 + ctx.r28.u32, temp.u32);
  ctx.r6.s64 = 0x200;
  ctx.r7.s64 = 0x210;
  ctx.r8.s64 = 0x220;
  ctx.r9.s64 = 0x230;
  VLOAD(v1, r3, r6);
  VLOAD(v2, r3, r7);
  VLOAD(v3, r3, r8);
  VLOAD(v4, r3, r9);
  ctx.fpscr.SetFlushMode(ctx.vscr.nj);
  SETVF(v5, simde_mm_add_ps(VF(v1), VF(v2)));
  SETVF(v6, simde_mm_sub_ps(VF(v1), VF(v2)));
  SETVF(v7, rex::ppc::simd::MultiplyAdd(VF(v1), VF(v2), VF(v3), ctx.vscr.nj));
  SETVF(v8, rex::ppc::simd::NegativeMultiplySubtract(VF(v1), VF(v2), VF(v3), ctx.vscr.nj));
  SETVI(v9, rex::ppc::simd::PermuteBytes(VI(v1), VI(v2), VI(v4)));
  SETVI(v10, simde_mm_shuffle_epi32(VI(v3), 0x55));
  SETVI(v11, simde_mm_and_si128(VI(v1), VI(v2)));
  SETVI(v12, simde_mm_or_si128(VI(v1), VI(v2)));
  SETVI(v13, simde_mm_xor_si128(VI(v1), VI(v2)));
  SETVI(v14, simde_mm_setzero_si128());
  SETVF(v40, simde_mm_add_ps(VF(v1), VF(v2)));
  SETVF(v41, simde_mm_mul_ps(VF(v1), VF(v2)));
  SETVF(v42, rex::ppc::simd::MultiplyAdd(VF(v1), VF(v2), VF(v42), ctx.vscr.nj));
  SETVF(v43, rex::ppc::simd::NegativeMultiplySubtract(VF(v1), VF(v2), VF(v43), ctx.vscr.nj));
  SETVF(v44, rex::ppc::simd::DotProduct4(VF(v1), VF(v2), ctx.vscr.nj));
  SETVI(v100, simde_mm_xor_si128(VI(v1), VI(v2)));
  SETVI(v101, simde_mm_or_si128(VI(v40), VI(v41)));
  SETVI(v102, simde_mm_xor_si128(simde_mm_or_si128(VI(v40), VI(v41)), simde_mm_set1_epi32(-1)));
  VLOAD(v70, r3, r6);
  ctx.r10.s64 = 0x300;
  VSTORE(v101, r3, r10);
  ctx.r11.s64 = 0x310;
  VSTORE(v7, r3, r11);
  ctx.lr = g_after_bl;
  AotSub(ctx, base);
  ctx.r13.s64 = 5;
  ctx.ctr.u64 = ctx.r13.u64;
  ctx.r14.s64 = 0;
loc_gen:
  ctx.r14.s64 = ctx.r14.s64 + 1;
  ctx.cr0.Compare<i32>(ctx.r14.s32, 3, ctx.xer);
  --ctx.ctr.u64;
  if (ctx.ctr.u32 != 0 && !ctx.cr0.eq)
    goto loc_gen;
  ctx.r13.s64 = 1;
  ctx.ctr.u64 = ctx.r13.u64;
  --ctx.ctr.u64;
  if (ctx.ctr.u32 == 0)
    goto loc_zero;
  ctx.r15.s64 = 99;
loc_zero:
  ctx.r16.s64 = 65536;
  ctx.r16.u64 = ctx.r16.u64 | (g_tgt & 0xFFFF);
  ctx.ctr.u64 = ctx.r16.u64;
  goto loc_tgt;
loc_tgt:
  ctx.r16.s64 = kHostPc;
  ctx.r16.u64 = ctx.r16.u64 | 0;
  ctx.ctr.u64 = ctx.r16.u64;
  ctx.lr = g_after_bctrl;
  HostAddOne(ctx, base);
  ctx.lr = ctx.r18.u64;
  ctx.cr0.Compare<i32>(ctx.r5.s32, 3, ctx.xer);
  if (ctx.cr0.eq)
    return;
  ctx.r31.s64 = 0xDEAD;
  return;
}

void SetupKitchenSink(GuestMemory& m) {
  Rng rng{77};
  for (uint32_t i = 0; i < 12; ++i)
    m.PutF(kData + 0x200 + 4 * i, rng.Unit() * 8.0f - 4.0f);
  for (uint32_t i = 0; i < 16; ++i)
    m.base[kData + 0x230 + i] = static_cast<uint8_t>(rng.Next() & 0x1F);
}

}  // namespace

TEST_CASE("Kitchen sink program matches AOT", "[ppc_vm]") {
  for (bool fuse : {false, true}) {
    DYNAMIC_SECTION((fuse ? "fused" : "unfused")) {
      GuestMemory vm_mem, aot_mem;
      ppcasm::Asm a(kCode);
      GuestKitchenSink(a);
      g_tgt = a.Address("tgt");
      a.Place(vm_mem.base);
      a.Place(aot_mem.base);
      SetupKitchenSink(vm_mem);
      SetupKitchenSink(aot_mem);
      PPCContext vm_ctx, aot_ctx;
      ResetContext(vm_ctx);
      CopyContext(aot_ctx, vm_ctx);

      Vm vm(VmOptions{.fuse = fuse});
      vm.RegisterHostFunction(kHostPc, &HostAddOne);
      const bool ok = vm.Call(vm_ctx, vm_mem.base, kCode);
      INFO("fault at " << std::hex << vm.fault_pc() << " word " << vm.fault_word());
      REQUIRE(ok);
      AotKitchenSink(aot_ctx, aot_mem.base);

      const std::string diff = DiffContexts(vm_ctx, aot_ctx);
      INFO(diff);
      CHECK(diff.empty());
      CHECK(std::memcmp(vm_mem.base, aot_mem.base, GuestMemory::kSize) == 0);

      // Spot checks against values worked out by hand.
      CHECK(vm_ctx.r15.u64 != 99);                       // bdz skipped li r15,99
      CHECK(vm_ctx.r14.u64 == 3);                        // bdnzf stopped on eq
      CHECK(vm_ctx.r17.u64 == 0x5A5AA5A5);               // bctr skipped li r17,77
      CHECK(vm_ctx.r30.u64 == 0x20001);                  // host function saw r3
      CHECK(vm_ctx.r31.u64 != 0xDEAD);                   // beqlr returned
      CHECK(vm_mem.Get32(kData + 0x428) == 0xFFFFFFFF);  // or r10,r4,r10 with r4 = -7
      CHECK(vm_mem.Get32(kData + 0x41C) == 0xFFFFFFE7);  // (-7 << 2) + 3
      if (fuse)
        CHECK(vm.stats().fused >= 4);
      CHECK(vm_ctx.r12.s64 == static_cast<int64_t>((-7 & 0xF0)) + 1);
    }
  }
}

TEST_CASE("Native pattern hooks replace XDK byte loops with identical state", "[ppc_vm]") {
  auto build = [](ppcasm::Asm& a) {
    a.mflr(20);
    a.lis(3, 0x0004);
    a.li(4, 0xAB);
    a.li(5, 1000);
    a.bl("memset");
    a.lis(3, 0x0005);
    a.lis(4, 0x0004);
    a.li(5, 999);
    a.bl("memcpy");
    a.li(5, 0);
    a.bl("memset");
    a.lis(4, 0x0004);
    a.addi(3, 4, 1);
    a.li(5, 64);
    a.bl("memcpy");  // overlapping forward copy
    a.mtlr(20);
    a.blr();
    a.Label("memset");
    for (uint32_t w : NativePatternMatcher::XdkByteMemset())
      a.Emit(w);
    a.Label("memcpy");
    for (uint32_t w : NativePatternMatcher::XdkByteMemcpy())
      a.Emit(w);
  };
  GuestMemory hooked_mem, plain_mem;
  ppcasm::Asm a(kCode);
  build(a);
  a.Place(hooked_mem.base);
  a.Place(plain_mem.base);
  for (uint32_t i = 0; i < 0x1000; ++i) {
    hooked_mem.base[0x40000 + i] = plain_mem.base[0x40000 + i] = static_cast<uint8_t>(i * 7);
  }
  PPCContext hooked, plain;
  ResetContext(hooked);
  CopyContext(plain, hooked);

  Vm with_hooks(VmOptions{.native_patterns = true});
  with_hooks.SetPatternMatcher(NativePatternMatcher::WithDefaults());
  Vm without(VmOptions{.native_patterns = false});
  without.SetPatternMatcher(NativePatternMatcher::WithDefaults());
  REQUIRE(with_hooks.Call(hooked, hooked_mem.base, kCode));
  REQUIRE(without.Call(plain, plain_mem.base, kCode));

  CHECK(with_hooks.stats().native_hooks == 2);
  CHECK(without.stats().native_hooks == 0);
  const std::string diff = DiffContexts(hooked, plain);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(std::memcmp(hooked_mem.base, plain_mem.base, GuestMemory::kSize) == 0);
  CHECK(hooked_mem.base[0x50000 + 998] == 0xAB);
}

TEST_CASE("Unsupported instructions stop the VM with their address", "[ppc_vm]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  a.li(3, 1);
  a.Emit(0x44000002);  // sc
  a.blr();
  a.Place(mem.base);
  PPCContext ctx;
  ResetContext(ctx);
  Vm vm;
  CHECK_FALSE(vm.Call(ctx, mem.base, kCode));
  CHECK(vm.fault_pc() == kCode + 4);
  CHECK(vm.fault_word() == 0x44000002);
  CHECK(ctx.r3.u64 == 1);
}

TEST_CASE("Regions link once and are reused across calls", "[ppc_vm]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  a.li(3, 0);
  a.li(4, 100);
  a.mtctr(4);
  a.b("far");
  for (int i = 0; i < 8; ++i)
    a.nop();
  a.Label("far");
  a.Label("loop");
  a.addi(3, 3, 2);
  a.bdnz("loop");
  a.blr();
  a.Place(mem.base);
  PPCContext ctx;
  ResetContext(ctx);
  Vm vm;
  REQUIRE(vm.Call(ctx, mem.base, kCode));
  CHECK(ctx.r3.u64 == 200);
  const auto regions = vm.stats().regions;
  const auto links = vm.stats().links;
  CHECK(regions == 2);
  CHECK(links == 1);
  ResetContext(ctx);
  REQUIRE(vm.Call(ctx, mem.base, kCode));
  CHECK(ctx.r3.u64 == 200);
  CHECK(vm.stats().regions == regions);
  CHECK(vm.stats().links == links);
}

TEST_CASE("Calling a registered host address runs the host function", "[ppc_vm]") {
  GuestMemory mem;
  PPCContext ctx;
  ResetContext(ctx);
  ctx.r3.u64 = 41;
  Vm vm;
  vm.RegisterHostFunction(kHostPc, &HostAddOne);
  REQUIRE(vm.Call(ctx, mem.base, kHostPc));
  CHECK(ctx.r30.u64 == 42);
}

namespace {

// Every superinstruction shape next to the operand aliasing that must keep it unfused, a rotated
// string loop and while loop, a return stack deeper than its ring and a return through an edited
// link register.
void GuestFusionEdges(ppcasm::Asm& a) {
  a.mflr(28);
  a.lwz(5, 0, 3);  // load pair
  a.lwz(6, 4, 3);
  a.stw(5, 0, 4);  // store pair
  a.stw(6, 4, 4);
  a.xor_(8, 5, 6);  // ALU pair, second operand from a register
  a.mullw(8, 8, 6);
  a.add(9, 5, 5);  // ALU pair whose first op reads its own destination twice
  a.and_(9, 9, 6);
  a.or_(10, 5, 6);  // both operands of the second op are the first result: not fused
  a.add(10, 10, 10);
  a.mullw(11, 5, 6);  // first result as the second operand
  a.xor_(11, 6, 11);
  a.add(12, 5, 6);  // different destinations: not fused
  a.xor_(13, 12, 7);
  a.mr(21, 3);
  a.lwz(21, 8, 21);  // the first load replaces the base: not a pair
  a.lwz(22, 12, 21);
  a.cmpwi(0, 5, 0);  // if conversion, addi
  a.beq(0, "skip1");
  a.addi(14, 14, 1);
  a.Label("skip1");
  a.cmplwi(0, 6, 5);  // if conversion, li
  a.bge(0, "skip2");
  a.li(15, 77);
  a.Label("skip2");
  a.lfs(1, 16, 3);  // FP load pair
  a.lfs(2, 20, 3);
  a.fcmpu(1, 1, 2);  // FP compare and branch
  a.blt(1, "flt");
  a.li(16, 1);
  a.b("fdone");
  a.Label("flt");
  a.li(16, 2);
  a.Label("fdone");
  a.stfs(2, 32, 4);  // FP store pair
  a.stfs(1, 36, 4);
  a.addi(23, 20, -1);  // string hash; the back edge rotates the load, compare and branch
  a.li(24, 0);
  a.Label("sloop");
  a.lbzu(25, 1, 23);
  a.cmplwi(0, 25, 0);
  a.beq(0, "sdone");
  a.xor_(24, 24, 25);
  a.mullw(24, 24, 6);
  a.b("sloop");
  a.Label("sdone");
  a.stw(24, 8, 4);
  a.li(26, 0);  // while loop; the back edge rotates the compare and branch
  a.li(27, 0);
  a.Label("wloop");
  a.cmpwi(0, 26, 10);
  a.bge(0, "wdone");
  a.add(27, 27, 26);
  a.addi(26, 26, 1);
  a.b("wloop");
  a.Label("wdone");
  a.li(3, 40);  // 40 nested calls, more than the return ring holds
  a.bl("rec");
  a.mr(29, 3);
  a.bl("skip");  // returns 8 bytes past its link address
  a.li(31, 99);
  a.li(31, 98);
  a.li(17, 3);
  a.mtlr(28);
  a.blr();

  a.Label("rec");  // r3 = 2 * r3, one frame per level
  a.cmpwi(0, 3, 0);
  a.beqlr(0);
  a.mflr(0);
  a.stwu(1, -16, 1);
  a.stw(0, 8, 1);
  a.addi(3, 3, -1);
  a.bl("rec");
  a.addi(3, 3, 2);
  a.lwz(0, 8, 1);
  a.mtlr(0);
  a.addi(1, 1, 16);
  a.blr();

  a.Label("skip");
  a.mflr(30);
  a.addi(30, 30, 8);
  a.mtlr(30);
  a.blr();
}

constexpr char kFusionString[] = "hello, fused world";

void SetupFusionEdges(GuestMemory& m, PPCContext& c) {
  m.Put32(kData + 0, 0x12345678);
  m.Put32(kData + 4, 0x9ABCDEF1);
  m.Put32(kData + 8, kData + 0x40);
  m.Put32(kData + 0x4C, 0xCAFEF00D);
  m.PutF(kData + 16, 1.5f);
  m.PutF(kData + 20, 2.5f);
  std::memcpy(m.base + kData + 0x200, kFusionString, sizeof(kFusionString));
  c.r3.u64 = kData;
  c.r4.u64 = kData + 0x100;
  c.r1.u64 = kData + 0x8000;
  Gpr(c, 7).u64 = 0x0F0F0F0F;
  Gpr(c, 20).u64 = kData + 0x200;
}

}  // namespace

TEST_CASE("mtfsf and mffs do not leave a stale FPR forward for the next store", "[ppc_vm]") {
  // mtfsf with L set has 16 in the frD field position; mffs writes frD without forwarding it.
  constexpr uint32_t kMtfsfL = 63u << 26 | 1u << 25 | 7u << 17 | 1u << 16 | 2u << 11 | 711u << 1;
  constexpr uint32_t kMffsF16 = 63u << 26 | 16u << 21 | 583u << 1;
  for (const bool fuse : {false, true}) {
    GuestMemory mem;
    ppcasm::Asm a(kCode);
    a.lis(4, kData >> 16);
    a.lfd(22, 0, 4);  // ffwd now holds f22
    a.Emit(kMtfsfL);
    a.stfs(16, 8, 4);
    a.lfd(22, 0, 4);
    a.Emit(kMffsF16);
    a.stfs(16, 12, 4);
    a.blr();
    a.Place(mem.base);
    mem.Put32(kData, 0x3FF00000);  // f22 = 1.0: a stale forward would store 0x3F800000
    PPCContext ctx;
    ResetContext(ctx);
    ctx.f16.f64 = -2147483648.0;
    Vm vm(VmOptions{.fuse = fuse});
    REQUIRE(vm.Call(ctx, mem.base, kCode));
    INFO("fuse " << fuse);
    CHECK(mem.Get32(kData + 8) == 0xCF000000u);
    CHECK(mem.Get32(kData + 12) == rex::ppc::DoubleToSingle(ctx.f16.f64));
  }
}

TEST_CASE("Superinstructions match unfused lowering on aliasing and control flow edges",
          "[ppc_vm]") {
  GuestMemory mem[2];
  PPCContext ctx[2];
  uint64_t fused = 0;
  for (int f = 0; f < 2; ++f) {
    ppcasm::Asm a(kCode);
    GuestFusionEdges(a);
    a.Place(mem[f].base);
    ResetContext(ctx[f]);
    SetupFusionEdges(mem[f], ctx[f]);
    Vm vm(VmOptions{.fuse = f == 1});
    const bool ok = vm.Call(ctx[f], mem[f].base, kCode);
    INFO("fault at " << std::hex << vm.fault_pc() << " word " << vm.fault_word());
    REQUIRE(ok);
    if (f == 1)
      fused = vm.stats().fused;
  }
  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(std::memcmp(mem[0].base, mem[1].base, GuestMemory::kSize) == 0);
  CHECK(fused >= 12);

  // Values worked out by hand.
  const PPCContext& c = ctx[1];
  uint64_t h = 0;
  for (const char* p = kFusionString; *p; ++p) {
    h ^= static_cast<uint8_t>(*p);
    h = static_cast<uint64_t>(int64_t{static_cast<int32_t>(h)} *
                              int32_t{0x9ABCDEF1 - 0x100000000ll});
  }
  CHECK(mem[1].Get32(kData + 0x108) == static_cast<uint32_t>(h));
  CHECK(c.r22.u64 == 0xCAFEF00D);
  CHECK(c.r14.u64 == 1);   // r5 != 0
  CHECK(c.r15.u64 == 0);   // r6 >= 5 unsigned skipped li
  CHECK(c.r16.u64 == 2);   // 1.5 < 2.5
  CHECK(c.r27.u64 == 45);  // 0 + 1 + ... + 9
  CHECK(c.r29.u64 == 80);  // 40 levels of + 2
  CHECK(c.r31.u64 == 0);   // both li r31 skipped
  CHECK(c.r17.u64 == 3);
  CHECK(c.r1.u64 == kData + 0x8000);
  CHECK(Gpr(const_cast<PPCContext&>(c), 10).u64 == 2 * (0x12345678ull | 0x9ABCDEF1ull));
}

TEST_CASE("Wave 3 superinstructions match unfused lowering including aliasing edge cases",
          "[ppc_vm]") {
  GuestMemory mem[2];
  PPCContext ctx[2];
  uint64_t fused = 0;

  auto build = [](ppcasm::Asm& a) {
    a.mflr(28);
    // 1. MrPair + aliasing chain (r6 reads r5 just written)
    a.mr(5, 3);
    a.mr(6, 5);
    // 2. SrawiAlu with negative value (checks XER.CA and result)
    a.li(7, -19);
    a.srawi(8, 7, 2);
    a.add(9, 7, 8);
    // 3. StructLoad4 (lwz, lwz, lhz, lbz) + (lwz x4) + (lwz x3) + MixedLoadPair + WordStoreMulti
    a.lwz(10, 0, 3);
    a.lwz(11, 4, 3);
    a.lhz(12, 8, 3);
    a.lbz(13, 10, 3);
    a.stw(10, 0, 4);
    a.stw(11, 4, 4);
    a.stw(12, 8, 4);
    a.stw(13, 12, 4);
    a.lwz(14, 0, 4);
    a.lwz(15, 4, 4);
    a.lwz(16, 8, 4);
    a.stw(14, 16, 4);
    a.stw(15, 20, 4);
    a.stw(16, 24, 4);
    a.lhz(17, 8, 3);
    a.lbz(18, 10, 3);
    // Aliasing: 2nd load overwrites base register -> must NOT fuse all 4
    a.mr(19, 3);
    a.lwz(20, 0, 19);
    a.lwz(19, 12, 19);  // replaces base r19 with kData + 0x40
    a.lhz(21, 0, 19);
    a.lbz(22, 2, 19);
    // 4. AluRotateAlu: in-place and distinct regs + aliasing (rY == rT)
    a.add(10, 10, 11);
    a.rlwinm(10, 10, 3, 0, 31);
    a.xor_(10, 10, 12);
    a.add(23, 14, 15);
    a.rlwinm(24, 23, 5, 4, 27);
    a.xor_(25, 24, 24);  // rY == rT aliasing
    // 5. RotateAlu2 + aliasing (rD == rT)
    a.rlwinm(8, 10, 7, 0, 24);
    a.xor_(10, 10, 8);
    a.rlwinm(8, 10, 11, 16, 31);
    a.xor_(10, 10, 8);
    // 6. AluPairDiff (MAC: mullw rT; add rD, rD, rT) + rD == rA aliasing
    a.mullw(26, 10, 11);
    a.add(14, 14, 26);
    a.mullw(26, 15, 11);
    a.add(15, 15, 26);
    // 7. AluPairStore & AluStore + aliasing (rP == rD must NOT fuse)
    a.addi(27, 4, 0x40);
    a.add(10, 10, 14);
    a.mullw(10, 10, 13);
    a.stwu(10, 4, 27);
    a.add(11, 11, 10);
    a.stw(11, 8, 27);
    // Aliasing: add writes r29, stw uses r29 as base -> must stay unfused and match!
    a.mr(29, 4);
    a.li(8, 0x60);
    a.add(29, 29, 8);
    a.stw(29, 0, 29);
    // 8. AluStoreStepBdnz + StwuBdnz + AddiCmpBranch
    a.li(8, 4);
    a.mtctr(8);
    a.addi(29, 4, 0x80);
    a.Label("asb");
    a.add(11, 11, 14);
    a.stw(11, 0, 29);
    a.addi(29, 29, 4);
    a.bdnz("asb");
    a.li(8, 3);
    a.mtctr(8);
    a.Label("stwu_loop");
    a.stwu(11, 4, 29);
    a.bdnz("stwu_loop");
    a.li(8, 5);
    a.Label("acb");
    a.add(11, 11, 8);
    a.addi(8, 8, -1);
    a.cmpwi(0, 8, 0);
    a.bne(0, "acb");
    // 9. ScanAluLoop: 0-op (3-insn lbzu, lhzu, lwzu), 1-op (add), 2-op (xor+mullw & signed cmp)
    a.addi(29, 3, 0x200 - 1);
    a.Label("scan0");
    a.lbzu(8, 1, 29);
    a.cmplwi(0, 8, 0);
    a.bne(0, "scan0");
    a.addi(29, 3, 0x220 - 2);
    a.Label("scanh");
    a.lhzu(8, 2, 29);
    a.cmplwi(0, 8, 0);
    a.bne(0, "scanh");
    a.addi(29, 3, 0x200 - 1);
    a.li(30, 0);
    a.Label("scan1");
    a.lbzu(8, 1, 29);
    a.cmplwi(0, 8, 0);
    a.beq(0, "scan1_done");
    a.add(30, 30, 8);
    a.b("scan1");
    a.Label("scan1_done");
    a.addi(29, 3, 0x200 - 1);
    a.li(31, 7);
    a.li(26, 33);
    a.Label("scan2");
    a.lbzu(8, 1, 29);
    a.cmpwi(2, 8, 0);
    a.beq(2, "scan2_done");
    a.add(31, 31, 8);
    a.mullw(31, 31, 26);
    a.b("scan2");
    a.Label("scan2_done");
    // 10. PtrChaseLoop: linked list walk with counter
    a.addi(29, 3, 0x300);
    a.li(26, 0);
    a.Label("ptr_walk");
    a.lwz(29, 0, 29);
    a.cmplwi(3, 29, 0);
    a.beq(3, "ptr_done");
    a.addi(26, 26, 1);
    a.b("ptr_walk");
    a.Label("ptr_done");
    // 11. FpBlock (N=6,4,3), FpTripleArith, FpPairArith (with dest->src aliasing), FpBlockStoreBdnz
    a.li(8, 2);
    a.mtctr(8);
    a.addi(29, 3, 0x400);
    a.Label("fploop");
    a.lfs(1, 0, 29);
    a.lfs(2, 4, 29);
    a.lfs(3, 8, 29);
    a.lfs(4, 12, 29);
    a.lfs(5, 16, 29);
    a.lfs(6, 20, 29);
    a.fmadds(5, 1, 2, 5);
    a.fmuls(4, 4, 3);
    a.fmuls(6, 6, 3);
    a.fmadds(1, 4, 2, 1);
    a.fmadds(2, 5, 2, 2);
    a.fmadds(3, 6, 2, 3);
    a.fneg(5, 5);
    a.fmuls(5, 5, 4);
    a.fsubs(2, 6, 2);
    a.fadds(1, 1, 2);
    a.fmuls(1, 1, 3);
    a.stfs(1, 0, 29);
    a.stfs(2, 4, 29);
    a.stfs(3, 8, 29);
    a.stfs(4, 12, 29);
    a.stfs(5, 16, 29);
    a.stfs(6, 20, 29);
    a.addi(29, 29, 24);
    a.bdnz("fploop");
    // Cross-region CallDirectStub test
    a.bl_abs(kCode + 0x1000);
    a.mtlr(28);
    a.blr();
  };

  for (int f = 0; f < 2; ++f) {
    ppcasm::Asm a(kCode);
    build(a);
    a.Place(mem[f].base);
    // Remote callee at kCode + 0x1000
    ppcasm::Asm callee(kCode + 0x1000);
    callee.addi(30, 30, 123);
    callee.blr();
    callee.Place(mem[f].base);

    mem[f].Put32(kData + 0, 0x13579BDF);
    mem[f].Put32(kData + 4, 0x2468ACE0);
    mem[f].Put16(kData + 8, 0xBEEF);
    mem[f].base[kData + 10] = 0x5A;
    mem[f].Put32(kData + 12, kData + 0x40);
    mem[f].Put16(kData + 0x40, 0x4321);
    mem[f].base[kData + 0x42] = 0x99;
    std::memcpy(mem[f].base + kData + 0x200, "wave3-vm-test!", 15);
    mem[f].Put16(kData + 0x220, 0x1111);
    mem[f].Put16(kData + 0x222, 0x2222);
    mem[f].Put16(kData + 0x224, 0);
    // 4-node linked list
    mem[f].Put32(kData + 0x300, kData + 0x310);
    mem[f].Put32(kData + 0x310, kData + 0x320);
    mem[f].Put32(kData + 0x320, kData + 0x330);
    mem[f].Put32(kData + 0x330, 0);
    // 2 particles x 6 floats
    for (uint32_t k = 0; k < 12; ++k)
      mem[f].PutF(kData + 0x400 + 4 * k, 0.25f * static_cast<float>(k + 1) - 1.25f);

    ResetContext(ctx[f]);
    ctx[f].r3.u64 = kData;
    ctx[f].r4.u64 = kData + 0x1000;
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(ctx[f], mem[f].base, kCode));
    if (f == 1)
      fused = vm.stats().fused;
  }
  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(std::memcmp(mem[0].base, mem[1].base, GuestMemory::kSize) == 0);
  CHECK(fused >= 35);
  CHECK(ctx[1].r26.u64 == 3);
}

TEST_CASE("Wave 3 superinstructions match unfused on high (>= 0x80000000) non-plain addresses",
          "[ppc_vm]") {
  // Guest addresses >= 0x80000000 (XEX code/rodata and DLL segments) miss IsPlain() and tail-call
  // the slow paths. Verify every slow path matches unfused lowering with zero double-mutation,
  // including RotateLwzxFast when rT == rS (rlwinm r9, r9, 2, ... ; lwzx r10, r3, r9).
  constexpr uint32_t kHiBase = 0x82000000u;
  constexpr uint32_t kHiCode = kHiBase;
  constexpr uint32_t kHiData = kHiBase + 0x4000u;
  constexpr size_t kBufSize = 0x10000u;

  std::vector<uint8_t> buf[2];
  PPCContext ctx[2];
  for (int f = 0; f < 2; ++f) {
    buf[f].assign(kBufSize, 0);
    uint8_t* fake_base = buf[f].data() - kHiBase;
    auto put32 = [&](uint32_t ea, uint32_t v) {
      const uint32_t be = std::byteswap(v);
      std::memcpy(fake_base + ea, &be, 4);
    };
    auto put16 = [&](uint32_t ea, uint16_t v) {
      const uint16_t be = std::byteswap(v);
      std::memcpy(fake_base + ea, &be, 2);
    };
    auto putf = [&](uint32_t ea, float v) { put32(ea, std::bit_cast<uint32_t>(v)); };

    // Table for RotateLwzxFast (r9 = 3 -> offset 12 -> 0xCAFEBABE, NOT offset 48)
    for (uint32_t k = 0; k < 16; ++k)
      put32(kHiData + 4 * k, 0x11110000u + k);
    put32(kHiData + 12, 0xCAFEBABEu);
    put16(kHiData + 0x48, 0xBEEF);
    fake_base[kHiData + 0x4A] = 0x77;
    std::memcpy(fake_base + kHiData + 0x100, "highmem", 8);
    // Linked list at high addresses
    put32(kHiData + 0x200, kHiData + 0x210);
    put32(kHiData + 0x210, kHiData + 0x220);
    put32(kHiData + 0x220, 0);
    for (uint32_t k = 0; k < 6; ++k)
      putf(kHiData + 0x300 + 4 * k, 1.5f + static_cast<float>(k));

    ppcasm::Asm a(kHiCode);
    // RotateLwzxFast with rT == rS (the exact in-place shift case)
    a.li(9, 3);
    a.rlwinm(9, 9, 2, 0, 29);
    a.lwzx(10, 3, 9);
    // StructLoad4 slow path (lwz, lwz, lhz, lbz)
    a.lwz(11, 0, 3);
    a.lwz(12, 4, 3);
    a.lhz(13, 0x48, 3);
    a.lbz(14, 0x4A, 3);
    // WordLoadTriple + WordStoreMulti slow paths
    a.lwz(15, 0, 3);
    a.lwz(16, 4, 3);
    a.lwz(17, 8, 3);
    a.stw(15, 0x80, 3);
    a.stw(16, 0x84, 3);
    a.stw(17, 0x88, 3);
    // AluPairStore + AluStore + AluStoreStepBdnz slow paths
    a.addi(20, 3, 0x90);
    a.add(11, 11, 12);
    a.mullw(11, 11, 14);
    a.stwu(11, 4, 20);
    a.add(12, 12, 11);
    a.stw(12, 8, 20);
    a.li(8, 2);
    a.mtctr(8);
    a.addi(21, 3, 0xB0);
    a.Label("hi_asb");
    a.add(12, 12, 11);
    a.stw(12, 0, 21);
    a.addi(21, 21, 4);
    a.bdnz("hi_asb");
    // ScanAluLoop slow path
    a.addi(22, 3, 0x100 - 1);
    a.li(23, 0);
    a.li(24, 33);
    a.Label("hi_scan");
    a.lbzu(25, 1, 22);
    a.cmplwi(0, 25, 0);
    a.beq(0, "hi_scan_done");
    a.xor_(23, 23, 25);
    a.mullw(23, 23, 24);
    a.b("hi_scan");
    a.Label("hi_scan_done");
    // PtrChaseLoop slow path
    a.addi(26, 3, 0x200);
    a.li(27, 0);
    a.Label("hi_ptr");
    a.lwz(26, 0, 26);
    a.cmplwi(1, 26, 0);
    a.beq(1, "hi_ptr_done");
    a.addi(27, 27, 1);
    a.b("hi_ptr");
    a.Label("hi_ptr_done");
    // FpBlock + FpBlockStoreBdnz slow paths
    a.li(8, 1);
    a.mtctr(8);
    a.addi(28, 3, 0x300);
    a.Label("hi_fp");
    a.lfs(1, 0, 28);
    a.lfs(2, 4, 28);
    a.lfs(3, 8, 28);
    a.lfs(4, 12, 28);
    a.lfs(5, 16, 28);
    a.lfs(6, 20, 28);
    a.stfs(1, 0x40, 28);
    a.stfs(2, 0x44, 28);
    a.stfs(3, 0x48, 28);
    a.stfs(4, 0x4C, 28);
    a.stfs(5, 0x50, 28);
    a.stfs(6, 0x54, 28);
    a.addi(28, 28, 24);
    a.bdnz("hi_fp");
    a.blr();
    a.Place(fake_base);

    ResetContext(ctx[f]);
    ctx[f].r3.u64 = kHiData;
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(ctx[f], fake_base, kHiCode));
  }
  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(buf[0] == buf[1]);
  CHECK(ctx[1].r10.u64 == 0xCAFEBABEu);
  CHECK(ctx[1].r9.u64 == 12u);
  CHECK(ctx[1].r27.u64 == 2u);
}

TEST_CASE("Wave 4 superinstructions and loop leaf inlining match unfused and handle aliasing",
          "[ppc_vm]") {
  GuestMemory mem[2];
  PPCContext ctx[2];
  uint64_t fused = 0;

  auto build = [](ppcasm::Asm& a) {
    a.mflr(28);

    // 1. Loop leaf-call inlining: MrPairSetLr + SetLr + RotateAluSrawiAlu + CmpSkipAddiAlu +
    //    MrAddiCmpBranch (both normal and aliased). Also checks LR after loop leaf calls.
    a.li(14, 0x1357);
    a.li(15, -19);
    a.li(16, 12);
    a.Label("leaf_loop");
    a.mr(3, 14);
    a.mr(4, 15);
    a.bl("leaf_fn");
    a.add(14, 14, 3);
    a.bl("leaf_tiny");
    a.mr(15, 3);
    a.addi(16, 16, -1);
    a.cmpwi(0, 16, 0);
    a.bne(0, "leaf_loop");
    a.mflr(27);  // Captures LR set by the inlined leaf_tiny call!

    // Non-inlined leaf call (uses mflr/mtlr) inside loop + aliased MrAddiCmpBranch (rA == rD).
    a.li(16, 4);
    a.Label("alias_loop");
    a.bl("non_leaf_fn");
    a.mr(16, 16);
    a.addi(16, 16, -1);
    a.cmplwi(1, 16, 0);
    a.bne(1, "alias_loop");

    // 2. CmpSkipAddiAlu edge cases: taken/not-taken, addi & li, rX==rD1, rD1==rD2.
    a.li(17, 10);
    a.li(18, 25);
    a.cmpwi(2, 17, 10);
    a.beq(2, "csaa_skip1");
    a.addi(17, 17, 5);
    a.xor_(18, 17, 18);
    a.Label("csaa_skip1");
    a.cmpwi(2, 17, 99);
    a.beq(2, "csaa_skip2");
    a.addi(17, 17, 7);
    a.xor_(18, 17, 18);  // rX == rD1 aliasing
    a.Label("csaa_skip2");
    a.cmpw(3, 17, 18);
    a.bgt(3, "csaa_skip3");
    a.li(17, 42);
    a.add(17, 17, 18);  // li + rD1 == rD2 aliasing
    a.Label("csaa_skip3");

    // 3. CmpSkipAddi + bdnz loops: addi & li variants, plus external branch targeting bdnz.
    a.li(19, 8);
    a.mtctr(19);
    a.li(20, 0);
    a.li(21, -4);
    a.Label("csab_loop");
    a.addi(21, 21, 1);
    a.cmpwi(4, 21, 0);
    a.bge(4, "csab_skip");
    a.addi(20, 20, 3);
    a.Label("csab_skip");
    a.bdnz("csab_loop");

    a.li(19, 5);
    a.mtctr(19);
    a.li(22, 1);
    a.Label("csab_li_loop");
    a.cmpwi(5, 22, 3);
    a.beq(5, "csab_li_skip");
    a.li(22, 3);
    a.Label("csab_li_skip");
    a.bdnz("csab_li_loop");

    // External branch targeting bdnz must NOT fuse CmpSkipAddiBdnz.
    a.li(19, 4);
    a.mtctr(19);
    a.li(23, 0);
    a.b("csab_ext_entry");
    a.Label("csab_ext_loop");
    a.cmpwi(6, 23, 2);
    a.bge(6, "csab_ext_entry");
    a.addi(23, 23, 1);
    a.Label("csab_ext_entry");
    a.bdnz("csab_ext_loop");

    // 4. DoFpCompare edge cases: <, >, ==, -0.0 == +0.0, and NaN (unordered SO bit).
    a.lfs(20, 0, 29);   // -1.5f
    a.lfs(21, 4, 29);   // +2.5f
    a.lfs(22, 8, 29);   // -0.0f
    a.lfs(23, 12, 29);  // +0.0f
    a.lfs(24, 16, 29);  // NaN
    a.fcmpu(0, 20, 21);
    a.fcmpu(1, 21, 20);
    a.fcmpu(2, 22, 23);
    a.fcmpu(3, 24, 21);
    a.mfcr(24);
    a.fcmpu(4, 24, 21);
    a.bgt(4, "nan_taken");
    a.addi(24, 24, 1);
    a.Label("nan_taken");

    // 5. Standalone StructLoad4Mix + GatherAluStore (both stwu and stw, rT==rG and rT!=rG).
    a.mr(6, 30);  // struct array base
    a.mr(7, 31);  // output base
    a.lwz(8, 0, 6);
    a.lwz(9, 4, 6);
    a.lhz(10, 8, 6);
    a.lbz(11, 10, 6);
    a.add(8, 8, 9);
    a.rlwinm(8, 8, 3, 0, 31);
    a.xor_(8, 8, 10);
    a.rlwinm(12, 8, 2, 20, 29);
    a.lwzx(12, 12, 26);  // rT == rG (r12)
    a.add(8, 8, 12);
    a.mullw(8, 8, 11);
    a.stwu(8, 4, 7);

    // Distinct rT != rG + non-updating stw
    a.rlwinm(12, 8, 2, 20, 29);
    a.lwzx(13, 12, 26);  // rT (13) != rG (12)
    a.xor_(8, 8, 13);
    a.add(8, 8, 11);
    a.stw(8, 8, 7);

    // 6. CountedStructLoop: ctr == 1, ctr == 5 (stw), and ctr == 1030 (> 1024 chunk boundary, stwu).
    auto emit_struct_loop = [&](const std::string& lbl, uint32_t count, bool stwu_out) {
      a.li(5, static_cast<int32_t>(count));
      a.mtctr(5);
      a.li(11, 0);
      a.Label(lbl);
      a.lwz(8, 0, 6);
      a.lwz(9, 4, 6);
      a.lhz(10, 8, 6);
      a.lbz(5, 10, 6);
      a.add(8, 8, 9);
      a.rlwinm(8, 8, 3, 0, 31);
      a.xor_(8, 8, 10);
      a.rlwinm(12, 8, 2, 20, 29);
      a.lwzx(12, 12, 26);
      a.add(8, 8, 12);
      a.mullw(8, 8, 5);
      if (stwu_out)
        a.stwu(8, 4, 7);
      else
        a.stw(8, 4, 7);
      a.add(11, 11, 8);
      a.stw(11, 4, 6);
      a.addi(6, 6, 12);
      a.bdnz(lbl);
    };
    emit_struct_loop("csl_one", 1, true);
    emit_struct_loop("csl_five_stw", 5, false);
    emit_struct_loop("csl_chunk", 1030, true);

    // 7. Standalone FpArith6 + FcmpSkipFp3Addi (taken & not-taken) + CountedFpArrayLoop
    //    (ctr == 1, ctr == 1030 crossing chunk boundary, plus variant without addi).
    a.lfs(10, 20, 29);  // dt = 0.25f
    a.lfs(11, 24, 29);  // g = -0.5f
    a.lfs(12, 28, 29);  // drag = 0.99f
    a.lfs(13, 32, 29);  // damp = 0.75f
    a.lfs(14, 36, 29);  // zero = 0.0f
    a.addi(6, 29, 0x100);
    auto emit_fp_loop = [&](const std::string& lbl, uint32_t count, bool with_addi) {
      a.li(5, static_cast<int32_t>(count));
      a.mtctr(5);
      a.Label(lbl);
      a.lfs(1, 0, 6);
      a.lfs(2, 4, 6);
      a.lfs(3, 8, 6);
      a.lfs(4, 12, 6);
      a.lfs(5, 16, 6);
      a.lfs(6, 20, 6);
      a.fmadds(5, 11, 10, 5);
      a.fmuls(4, 4, 12);
      a.fmuls(6, 6, 12);
      a.fmadds(1, 4, 10, 1);
      a.fmadds(2, 5, 10, 2);
      a.fmadds(3, 6, 10, 3);
      a.fcmpu(0, 2, 14);
      a.bge(0, lbl + "_ok");
      a.fneg(2, 2);
      a.fneg(5, 5);
      a.fmuls(5, 5, 13);
      if (with_addi)
        a.addi(25, 25, 1);
      a.Label(lbl + "_ok");
      a.stfs(1, 0, 6);
      a.stfs(2, 4, 6);
      a.stfs(3, 8, 6);
      a.stfs(4, 12, 6);
      a.stfs(5, 16, 6);
      a.stfs(6, 20, 6);
      a.addi(6, 6, 24);
      a.bdnz(lbl);
    };
    a.li(25, 0);
    emit_fp_loop("fp_one", 1, true);
    emit_fp_loop("fp_noaddi", 4, false);
    emit_fp_loop("fp_chunk", 1030, true);

    // 8. Chunked ScanAluLoop crossing 1024-byte chunk boundary + negative-disp backward scan.
    a.addi(6, 29, 0x7000 - 1);
    a.li(9, 7);
    a.li(10, 33);
    a.Label("scan_long");
    a.lbzu(8, 1, 6);
    a.cmplwi(0, 8, 0);
    a.beq(0, "scan_long_done");
    a.xor_(9, 9, 8);
    a.mullw(9, 9, 10);
    a.b("scan_long");
    a.Label("scan_long_done");

    // Backward scan (disp == -1)
    a.addi(6, 29, 0x7600 + 16);
    a.li(12, 0);
    a.Label("scan_back");
    a.lbzu(8, -1, 6);
    a.cmplwi(1, 8, 0);
    a.beq(1, "scan_back_done");
    a.add(12, 12, 8);
    a.b("scan_back");
    a.Label("scan_back_done");

    a.mtlr(28);
    a.blr();

    // Helper leaf functions placed after caller return.
    a.Label("leaf_fn");
    a.rlwinm(5, 3, 7, 0, 24);
    a.xor_(3, 3, 5);
    a.srawi(5, 4, 3);
    a.xor_(3, 3, 5);
    a.cmpwi(7, 3, 0);
    a.bge(7, "leaf_pos");
    a.addi(3, 3, 17);
    a.xor_(3, 3, 4);
    a.Label("leaf_pos");
    a.blr();

    a.Label("leaf_tiny");
    a.addi(3, 3, 5);
    a.blr();

    a.Label("non_leaf_fn");
    a.mflr(29 - 10);  // r19 saves lr -> makes it non-leaf, must not inline
    a.addi(14, 14, 1);
    a.mtlr(19);
    a.blr();
  };

  constexpr uint32_t kTable = kData;
  constexpr uint32_t kStructs = kData + 0x2000;
  constexpr uint32_t kOut = kData + 0x10000;
  constexpr uint32_t kFpBase = kData + 0x20000;

  for (int f = 0; f < 2; ++f) {
    ppcasm::Asm a(kCode);
    build(a);
    a.Place(mem[f].base);

    for (uint32_t k = 0; k < 1024; ++k)
      mem[f].Put32(kTable + 4 * k, 0x9E3779B9u * (k + 1));
    for (uint32_t k = 0; k < 1040; ++k) {
      const uint32_t off = kStructs + 12 * k;
      mem[f].Put32(off + 0, 0x10000001u * (k + 1));
      mem[f].Put32(off + 4, 0x01010101u ^ (k * 17));
      mem[f].Put16(off + 8, static_cast<uint16_t>((k * 37) & 0xFFFF));
      mem[f].base[off + 10] = static_cast<uint8_t>((k * 13 + 3) & 0xFF);
    }
    // FP constants
    mem[f].PutF(kFpBase + 0, -1.5f);
    mem[f].PutF(kFpBase + 4, 2.5f);
    mem[f].PutF(kFpBase + 8, -0.0f);
    mem[f].PutF(kFpBase + 12, +0.0f);
    mem[f].Put32(kFpBase + 16, 0x7FC00000u);  // quiet NaN
    mem[f].PutF(kFpBase + 20, 0.25f);
    mem[f].PutF(kFpBase + 24, -0.5f);
    mem[f].PutF(kFpBase + 28, 0.99f);
    mem[f].PutF(kFpBase + 32, 0.75f);
    mem[f].PutF(kFpBase + 36, 0.0f);
    // 1040 particles x 6 floats (mix of positive and negative y so bounce triggers often)
    for (uint32_t k = 0; k < 1040; ++k) {
      const uint32_t off = kFpBase + 0x100 + 24 * k;
      mem[f].PutF(off + 0, 0.1f * static_cast<float>(k % 17));
      mem[f].PutF(off + 4, (k % 3 == 0) ? -0.25f : 1.5f);
      mem[f].PutF(off + 8, -0.3f * static_cast<float>(k % 11));
      mem[f].PutF(off + 12, 0.5f);
      mem[f].PutF(off + 16, (k % 3 == 0) ? -1.0f : 0.2f);
      mem[f].PutF(off + 20, -0.4f);
    }
    // 1100-byte string crossing chunk boundary
    for (uint32_t k = 0; k < 1100; ++k)
      mem[f].base[kFpBase + 0x7000 + k] = static_cast<uint8_t>('A' + (k % 26));
    mem[f].base[kFpBase + 0x7000 + 1100] = 0;
    // Backward-scan buffer: NUL at +0, 15 non-zero bytes at +1..+15
    mem[f].base[kFpBase + 0x7600] = 0;
    for (uint32_t k = 1; k <= 15; ++k)
      mem[f].base[kFpBase + 0x7600 + k] = static_cast<uint8_t>(k * 3);

    ResetContext(ctx[f]);
    ctx[f].r26.u64 = kTable;
    ctx[f].r29.u64 = kFpBase;
    ctx[f].r30.u64 = kStructs;
    ctx[f].r31.u64 = kOut;
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(ctx[f], mem[f].base, kCode));
    if (f == 1)
      fused = vm.stats().fused;
  }

  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(std::memcmp(mem[0].base, mem[1].base, GuestMemory::kSize) == 0);
  CHECK(fused >= 30);
  CHECK(ctx[1].r25.u64 > 300);  // bounce counter incremented across chunks
}

TEST_CASE("Wave 4 superinstructions match unfused on high (>= 0x80000000) non-plain addresses",
          "[ppc_vm]") {
  constexpr uint32_t kHiBase = 0x82000000u;
  constexpr uint32_t kHiCode = kHiBase;
  constexpr uint32_t kHiData = kHiBase + 0x4000u;
  constexpr size_t kBufSize = 0x20000u;

  std::vector<uint8_t> buf[2];
  PPCContext ctx[2];
  for (int f = 0; f < 2; ++f) {
    buf[f].assign(kBufSize, 0);
    uint8_t* fake_base = buf[f].data() - kHiBase;
    auto put32 = [&](uint32_t ea, uint32_t v) {
      const uint32_t be = std::byteswap(v);
      std::memcpy(fake_base + ea, &be, 4);
    };
    auto put16 = [&](uint32_t ea, uint16_t v) {
      const uint16_t be = std::byteswap(v);
      std::memcpy(fake_base + ea, &be, 2);
    };
    auto putf = [&](uint32_t ea, float v) { put32(ea, std::bit_cast<uint32_t>(v)); };

    const uint32_t kTable = kHiData;
    const uint32_t kStructs = kHiData + 0x2000;
    const uint32_t kOut = kHiData + 0x3000;
    const uint32_t kFp = kHiData + 0x4000;
    const uint32_t kStr = kHiData + 0x5000;

    for (uint32_t k = 0; k < 1024; ++k)
      put32(kTable + 4 * k, 0xA5A50000u ^ (k * 2654435761u));
    for (uint32_t k = 0; k < 8; ++k) {
      put32(kStructs + 12 * k + 0, 0x12345678u + k * 7);
      put32(kStructs + 12 * k + 4, 0x87654321u - k * 11);
      put16(kStructs + 12 * k + 8, static_cast<uint16_t>(0x100 + k * 19));
      fake_base[kStructs + 12 * k + 10] = static_cast<uint8_t>(5 + k);
    }
    putf(kFp + 0, 0.25f);
    putf(kFp + 4, -0.5f);
    putf(kFp + 8, 0.99f);
    putf(kFp + 12, 0.75f);
    putf(kFp + 16, 0.0f);
    for (uint32_t k = 0; k < 4; ++k) {
      const uint32_t off = kFp + 0x40 + 24 * k;
      putf(off + 0, 1.0f + static_cast<float>(k));
      putf(off + 4, (k & 1) ? -0.5f : 2.0f);
      putf(off + 8, -0.75f);
      putf(off + 12, 0.5f);
      putf(off + 16, -1.25f);
      putf(off + 20, 0.25f);
    }
    std::memcpy(fake_base + kStr, "high-address-wave4", 19);
    fake_base[kStr + 0x40] = 0;
    std::memcpy(fake_base + kStr + 0x41, "back", 4);

    ppcasm::Asm a(kHiCode);
    a.mflr(28);

    // Inlined leaf call at high code address (checks high LR preservation).
    a.li(14, 3);
    a.li(15, 0x55);
    a.Label("hi_leaf_loop");
    a.mr(3, 15);
    a.mr(4, 14);
    a.bl("hi_leaf");
    a.mr(15, 3);
    a.addi(14, 14, -1);
    a.cmpwi(0, 14, 0);
    a.bne(0, "hi_leaf_loop");
    a.mflr(27);

    // Standalone StructLoad4MixSlow + GatherAluStoreSlow (stwu & stw)
    a.mr(6, 30);
    a.mr(7, 31);
    a.lwz(8, 0, 6);
    a.lwz(9, 4, 6);
    a.lhz(10, 8, 6);
    a.lbz(11, 10, 6);
    a.add(8, 8, 9);
    a.rlwinm(8, 8, 3, 0, 31);
    a.xor_(8, 8, 10);
    a.rlwinm(12, 8, 2, 20, 29);
    a.lwzx(12, 12, 26);
    a.add(8, 8, 12);
    a.mullw(8, 8, 11);
    a.stwu(8, 4, 7);

    // CountedStructLoopSlow (stwu + stw)
    a.li(5, 3);
    a.mtctr(5);
    a.li(11, 0);
    a.Label("hi_csl1");
    a.lwz(8, 0, 6);
    a.lwz(9, 4, 6);
    a.lhz(10, 8, 6);
    a.lbz(5, 10, 6);
    a.add(8, 8, 9);
    a.rlwinm(8, 8, 3, 0, 31);
    a.xor_(8, 8, 10);
    a.rlwinm(12, 8, 2, 20, 29);
    a.lwzx(12, 12, 26);
    a.add(8, 8, 12);
    a.mullw(8, 8, 5);
    a.stwu(8, 4, 7);
    a.add(11, 11, 8);
    a.stw(11, 4, 6);
    a.addi(6, 6, 12);
    a.bdnz("hi_csl1");

    a.li(5, 2);
    a.mtctr(5);
    a.Label("hi_csl2");
    a.lwz(8, 0, 6);
    a.lwz(9, 4, 6);
    a.lhz(10, 8, 6);
    a.lbz(5, 10, 6);
    a.add(8, 8, 9);
    a.rlwinm(8, 8, 3, 0, 31);
    a.xor_(8, 8, 10);
    a.rlwinm(12, 8, 2, 20, 29);
    a.lwzx(12, 12, 26);
    a.add(8, 8, 12);
    a.mullw(8, 8, 5);
    a.stw(8, 4, 7);
    a.add(11, 11, 8);
    a.stw(11, 4, 6);
    a.addi(6, 6, 12);
    a.bdnz("hi_csl2");

    // CountedFpArrayLoopSlow (4 particles, mix of bounce and non-bounce)
    a.lfs(10, 0, 29);
    a.lfs(11, 4, 29);
    a.lfs(12, 8, 29);
    a.lfs(13, 12, 29);
    a.lfs(14, 16, 29);
    a.addi(6, 29, 0x40);
    a.li(5, 4);
    a.mtctr(5);
    a.li(25, 0);
    a.Label("hi_fp_loop");
    a.lfs(1, 0, 6);
    a.lfs(2, 4, 6);
    a.lfs(3, 8, 6);
    a.lfs(4, 12, 6);
    a.lfs(5, 16, 6);
    a.lfs(6, 20, 6);
    a.fmadds(5, 11, 10, 5);
    a.fmuls(4, 4, 12);
    a.fmuls(6, 6, 12);
    a.fmadds(1, 4, 10, 1);
    a.fmadds(2, 5, 10, 2);
    a.fmadds(3, 6, 10, 3);
    a.fcmpu(0, 2, 14);
    a.bge(0, "hi_fp_ok");
    a.fneg(2, 2);
    a.fneg(5, 5);
    a.fmuls(5, 5, 13);
    a.addi(25, 25, 1);
    a.Label("hi_fp_ok");
    a.stfs(1, 0, 6);
    a.stfs(2, 4, 6);
    a.stfs(3, 8, 6);
    a.stfs(4, 12, 6);
    a.stfs(5, 16, 6);
    a.stfs(6, 20, 6);
    a.addi(6, 6, 24);
    a.bdnz("hi_fp_loop");

    // ScanAluLoopSlow (forward + backward)
    a.addi(6, 29, 0x1000 - 1);
    a.li(16, 1);
    a.li(17, 31);
    a.Label("hi_scan_f");
    a.lbzu(18, 1, 6);
    a.cmplwi(2, 18, 0);
    a.beq(2, "hi_scan_f_done");
    a.xor_(16, 16, 18);
    a.mullw(16, 16, 17);
    a.b("hi_scan_f");
    a.Label("hi_scan_f_done");

    a.addi(6, 29, 0x1045);
    a.li(19, 0);
    a.Label("hi_scan_b");
    a.lbzu(18, -1, 6);
    a.cmplwi(3, 18, 0);
    a.beq(3, "hi_scan_b_done");
    a.add(19, 19, 18);
    a.b("hi_scan_b");
    a.Label("hi_scan_b_done");

    a.mtlr(28);
    a.blr();

    a.Label("hi_leaf");
    a.rlwinm(5, 3, 5, 0, 26);
    a.xor_(3, 3, 5);
    a.srawi(5, 4, 1);
    a.add(3, 3, 5);
    a.blr();

    a.Place(fake_base);

    ResetContext(ctx[f]);
    ctx[f].r26.u64 = kTable;
    ctx[f].r29.u64 = kFp;
    ctx[f].r30.u64 = kStructs;
    ctx[f].r31.u64 = kOut;
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(ctx[f], fake_base, kHiCode));
  }

  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(buf[0] == buf[1]);
  CHECK(ctx[1].r25.u64 == 2u);
  CHECK(ctx[1].r27.u64 > kHiCode);
}

TEST_CASE("Wave 5 PIC, millicode inlining, counted loops, and hot pairs match unfused",
          "[ppc_vm]") {
  GuestMemory mem[2];
  PPCContext ctx[2];
  uint64_t fused_count = 0;
  uint64_t indirect_misses = 0;

  constexpr uint32_t kMilliCode = kCode + 0x2000;   // Separate region for __savegprlr/__restgprlr
  constexpr uint32_t kCalleeCode = kCode + 0x4000;  // Separate region for PIC & CallDirect targets
  constexpr uint32_t kW5HostPc = kCode + 0x6000;
  constexpr uint32_t kStackTop = kData + 0x00080000;
  constexpr uint32_t kFillBuf = kData + 0x00100000;
  constexpr uint32_t kCopySrc = kData + 0x00140000;
  constexpr uint32_t kCopyDst = kData + 0x00180000;
  constexpr uint32_t kScanBuf = kData + 0x001C0000;
  constexpr uint32_t kGlobals = 0x00240000;  // Exact 64KB aligned for lis+lo tests!

  auto host_add = [](PPCContext& c, uint8_t*) { c.r3.u64 = c.r3.u64 + c.r4.u64 + 7; };

  for (int f = 0; f < 2; ++f) {
    // Region 1: MSVC-style __savegprlr_27 (5 regs: odd count) and __restgprlr_27, plus
    // __savegprlr_26 (6 regs: even count) and __restgprlr_26.
    ppcasm::Asm m(kMilliCode);
    m.Label("save27");
    for (uint32_t r = 27; r <= 31; ++r)
      m.std_(r, -static_cast<int32_t>((32 - r) * 8 + 8), 1);
    m.stw(12, -8, 1);
    m.blr();

    m.Label("rest27");
    for (uint32_t r = 27; r <= 31; ++r)
      m.ld(r, -static_cast<int32_t>((32 - r) * 8 + 8), 1);
    m.lwz(12, -8, 1);
    m.mtlr(12);
    m.blr();

    m.Label("save26");
    for (uint32_t r = 26; r <= 31; ++r)
      m.std_(r, -static_cast<int32_t>((32 - r) * 8 + 8), 1);
    m.stw(12, -8, 1);
    m.blr();

    m.Label("rest26");
    for (uint32_t r = 26; r <= 31; ++r)
      m.ld(r, -static_cast<int32_t>((32 - r) * 8 + 8), 1);
    m.lwz(12, -8, 1);
    m.mtlr(12);
    m.blr();
    m.Place(mem[f].base);

    const uint32_t addr_save27 = m.Address("save27");
    const uint32_t addr_rest27 = m.Address("rest27");
    const uint32_t addr_save26 = m.Address("save26");
    const uint32_t addr_rest26 = m.Address("rest26");

    // Region 2: Callees for PIC (monomorphic, bimorphic, megamorphic) and CallDirectMr1/2.
    ppcasm::Asm cal(kCalleeCode);
    cal.Label("pic0");
    cal.addi(3, 3, 11);
    cal.blr();

    cal.Label("pic1");
    cal.addi(3, 3, 29);
    cal.blr();

    cal.Label("pic2");
    cal.mr(3, 4);
    cal.blr();

    cal.Label("pic3");
    cal.li(3, -17);
    cal.blr();

    cal.Label("bctr_target");
    cal.addi(3, 3, 100);
    cal.blr();

    // Non-leaf callee using mflr r12; bl save27 + b rest27 (exercises MflrCallDirect ->
    // SaveGprLrInline<true> and ExitStub -> RestGprLrRet patching!).
    cal.Label("milli_odd");
    cal.mflr(12);
    cal.Emit(18u << 26 | ((addr_save27 - cal.pc()) & 0x03FFFFFC) | 1);
    cal.stwu(1, -96, 1);
    cal.mr(27, 3);
    cal.mr(28, 4);
    cal.add(3, 27, 28);
    cal.addi(1, 1, 96);
    cal.Emit(18u << 26 | ((addr_rest27 - cal.pc()) & 0x03FFFFFC));

    // Plain bl save26 (without mflr fusion) + b rest26 (even count -> NEON vrev64q_u8).
    cal.Label("milli_even");
    cal.mflr(12);
    cal.nop();  // breaks mflr+bl so CallDirectStub -> SaveGprLrInline<false> is exercised
    cal.Emit(18u << 26 | ((addr_save26 - cal.pc()) & 0x03FFFFFC) | 1);
    cal.stwu(1, -112, 1);
    cal.add(3, 3, 4);
    cal.addi(26, 3, 5);
    cal.mr(3, 26);
    cal.addi(1, 1, 112);
    cal.Emit(18u << 26 | ((addr_rest26 - cal.pc()) & 0x03FFFFFC));

    // Inline prologue (MflrStwStwu) + inline epilogue (EpilogueLwzMtlrBlr<true>).
    cal.Label("inline_frame");
    cal.mflr(0);
    cal.stw(0, -8, 1);
    cal.stwu(1, -64, 1);
    cal.add(3, 3, 4);
    cal.addi(1, 1, 64);
    cal.lwz(0, -8, 1);
    cal.mtlr(0);
    cal.blr();
    cal.Place(mem[f].base);

    const uint32_t addr_pic[4] = {cal.Address("pic0"), cal.Address("pic1"), cal.Address("pic2"),
                                  cal.Address("pic3")};
    const uint32_t addr_bctr = cal.Address("bctr_target");
    const uint32_t addr_milli_odd = cal.Address("milli_odd");
    const uint32_t addr_milli_even = cal.Address("milli_even");
    const uint32_t addr_inline_frame = cal.Address("inline_frame");

    // Seed table of 4 PIC target addresses + data for loops & globals.
    for (int i = 0; i < 4; ++i)
      mem[f].Put32(kData + 4 * i, addr_pic[i]);
    mem[f].Put32(kData + 16, addr_bctr);
    mem[f].Put32(kData + 20, kW5HostPc);

    // Seed float copy source (1030 floats) + int copy sources + UTF-16 scan buffers.
    for (uint32_t k = 0; k < 1040; ++k) {
      mem[f].PutF(kCopySrc + 4 * k, static_cast<float>(k) * 0.25f - 10.0f);
      mem[f].Put32(kCopySrc + 0x4000 + 4 * k, 0x11220000u + k);
      mem[f].Put16(kCopySrc + 0x8000 + 2 * k, static_cast<uint16_t>(0x3300u + k));
      mem[f].base[kCopySrc + 0xA000 + k] = static_cast<uint8_t>((k * 7 + 1) & 0xFF);
    }
    for (uint32_t k = 0; k < 1060; ++k)
      mem[f].Put16(kScanBuf + 2 * k, static_cast<uint16_t>(1 + (k % 200)));
    mem[f].Put16(kScanBuf + 2 * 1060, 0);
    // Backward UTF-16 scan buffer: 0 at +0, 8 non-zero halfwords at +2..+16
    mem[f].Put16(kScanBuf + 0x2000, 0);
    for (uint32_t k = 1; k <= 8; ++k)
      mem[f].Put16(kScanBuf + 0x2000 + 2 * k, static_cast<uint16_t>(k * 5));

    // Seed globals at kGlobals for LisMem tests.
    mem[f].Put32(kGlobals + 0x10, 0xCAFEBABEu);
    mem[f].Put16(kGlobals + 0x14, 0xBEEFu);
    mem[f].base[kGlobals + 0x16] = 0x5Au;
    mem[f].Put32(kGlobals + 0x20, 0x12345678u);
    mem[f].Put32(kGlobals + 0x24, 0x9ABCDEF0u);
    mem[f].PutF(kGlobals + 0x30, 3.25f);
    mem[f].Put32(kGlobals + 0x38, 0x40190000u);  // 6.25 double high
    mem[f].Put32(kGlobals + 0x3C, 0x00000000u);

    // Main test program at kCode.
    ppcasm::Asm a(kCode);
    a.mflr(25);

    // 1. Millicode & inline frame calls (each called twice: 1st links/patches, 2nd runs fast path).
    a.li(3, 10);
    a.li(4, 20);
    a.Emit(18u << 26 | ((addr_milli_odd - a.pc()) & 0x03FFFFFC) | 1);
    a.mr(3, 3);
    a.mr(4, 3);  // s1 == d0 aliasing into CallDirectMr2!
    a.Emit(18u << 26 | ((addr_milli_odd - a.pc()) & 0x03FFFFFC) | 1);

    a.mr(4, 3);  // CallDirectMr1
    a.Emit(18u << 26 | ((addr_milli_even - a.pc()) & 0x03FFFFFC) | 1);
    a.Emit(18u << 26 | ((addr_milli_even - a.pc()) & 0x03FFFFFC) | 1);

    a.mr(4, 3);
    a.Emit(18u << 26 | ((addr_inline_frame - a.pc()) & 0x03FFFFFC) | 1);
    // HostCallMr1
    a.mr(4, 3);
    a.Emit(18u << 26 | ((kW5HostPc - a.pc()) & 0x03FFFFFC) | 1);

    // 2. PIC tests: monomorphic, bimorphic, megamorphic MtctrPic & IndirectPic (bctrl + bctr + blrl).
    a.li(14, 0);
    a.li(15, 16);
    a.Label("pic_loop");
    // Monomorphic MtctrPic<true>
    a.lwz(12, 0, 29);
    a.mtctr(12);
    a.bctrl();
    // Bimorphic MtctrPic<true> (alternates pic0 and pic1)
    a.rlwinm(11, 15, 2, 29, 29);
    a.lwzx(12, 29, 11);
    a.mtctr(12);
    a.bctrl();
    // Megamorphic IndirectPic<kCtr, true> (cycles all 4 targets; nop breaks mtctr+bctrl)
    a.rlwinm(11, 15, 2, 28, 29);
    a.lwzx(12, 29, 11);
    a.mtctr(12);
    a.nop();
    a.bctrl();
    // Host function via MtctrPic<true>
    a.lwz(12, 20, 29);
    a.mtctr(12);
    a.bctrl();
    a.add(14, 14, 3);
    a.addic_(15, 15, -1);  // AddicRcBranch!
    a.bne(0, "pic_loop");

    // bctr via helper + blrl
    a.bl("test_bctr_helper");
    a.lwz(12, 0, 29);
    a.mtlr(12);
    a.Emit(0x4E800021u);  // blrl (IndirectPic<kLr, true>)
    a.add(14, 14, 3);

    // 3. DwordBlock (5 regs = odd, 6 regs = even) & DwordPair (store + load).
    a.addi(6, 1, -256);
    for (uint32_t r = 16; r <= 20; ++r)
      a.std_(r, static_cast<int32_t>((r - 16) * 8), 6);
    for (uint32_t r = 16; r <= 20; ++r)
      a.li(r, 0);
    for (uint32_t r = 16; r <= 20; ++r)
      a.ld(r, static_cast<int32_t>((r - 16) * 8), 6);
    a.std_(16, 64, 6);
    a.std_(17, 72, 6);
    a.ld(18, 64, 6);
    a.ld(19, 72, 6);

    // 4. CountedWordFillLoop<4>, <2>, <1> (including > 4096 chunk boundary!).
    a.lis(6, static_cast<int32_t>(kFillBuf >> 16));
    a.lis(7, 0x5A5A);
    a.ori(7, 7, 0xC3C3);
    a.li(5, 4100);
    a.mtctr(5);
    a.Label("fill4");
    a.stw(7, 0, 6);
    a.stw(7, 4, 6);
    a.stw(7, 8, 6);
    a.stw(7, 12, 6);
    a.addi(6, 6, 16);
    a.bdnz("fill4");

    a.li(5, 7);
    a.mtctr(5);
    a.Label("fill2");
    a.stw(7, 0, 6);
    a.stw(7, 4, 6);
    a.addi(6, 6, 8);
    a.bdnz("fill2");

    a.li(5, 5);
    a.mtctr(5);
    a.Label("fill1");
    a.stw(7, 0, 6);
    a.addi(6, 6, 4);
    a.bdnz("fill1");

    // 5. CountedUpdateCopyLoop: lfsu+stfsu+bdnz (1030 iters strided + overlap!), lwzu/stwu, lhzu/sthu, lbzu/stbu.
    a.lis(6, static_cast<int32_t>(kCopySrc >> 16));
    a.addi(6, 6, -4);
    a.lis(7, static_cast<int32_t>(kCopyDst >> 16));
    a.addi(7, 7, -16);
    a.li(5, 1030);
    a.mtctr(5);
    a.Label("fpcopy");
    a.Emit(ppcasm::Asm::D(49, 1, 6, 4));   // lfsu f1, 4(r6)
    a.Emit(ppcasm::Asm::D(53, 1, 7, 16));  // stfsu f1, 16(r7)
    a.bdnz("fpcopy");

    // Overlapping forward float copy (dst = src + 4)
    a.lis(6, static_cast<int32_t>(kCopyDst >> 16));
    a.addi(6, 6, -4);
    a.lis(7, static_cast<int32_t>(kCopyDst >> 16));
    a.li(5, 12);
    a.mtctr(5);
    a.Label("fpcopy_ovl");
    a.Emit(ppcasm::Asm::D(49, 2, 6, 4));
    a.Emit(ppcasm::Asm::D(53, 2, 7, 4));
    a.bdnz("fpcopy_ovl");

    // Integer update copy loops: lwzu/stwu, lhzu/sthu, lbzu/stbu
    auto load_addr = [&](uint32_t reg, uint32_t addr) {
      a.lis(reg, static_cast<int32_t>(addr >> 16));
      a.ori(reg, reg, addr & 0xFFFFu);
    };
    load_addr(6, kCopySrc + 0x4000 - 4);
    load_addr(7, kCopyDst + 0x8000 - 4);
    a.li(5, 25);
    a.mtctr(5);
    a.Label("u32copy");
    a.lwzu(8, 4, 6);
    a.stwu(8, 4, 7);
    a.bdnz("u32copy");

    load_addr(6, kCopySrc + 0x8000 - 2);
    load_addr(7, kCopyDst + 0xA000 - 2);
    a.li(5, 19);
    a.mtctr(5);
    a.Label("u16copy");
    a.lhzu(8, 2, 6);
    a.Emit(ppcasm::Asm::D(45, 8, 7, 2));  // sthu r8, 2(r7)
    a.bdnz("u16copy");

    load_addr(6, kCopySrc + 0xA000 - 1);
    load_addr(7, kCopyDst + 0xC000 - 1);
    a.li(5, 33);
    a.mtctr(5);
    a.Label("u8copy");
    a.lbzu(8, 1, 6);
    a.Emit(ppcasm::Asm::D(39, 8, 7, 1));  // stbu r8, 1(r7)
    a.bdnz("u8copy");

    // 6. ScanStepLoop: UTF-16 wcslen (> 1024 elems) + backward negative-step fallback.
    a.lis(11, static_cast<int32_t>(kScanBuf >> 16));
    a.Label("wcslen_f");
    a.lhz(10, 0, 11);
    a.addi(11, 11, 2);
    a.cmplwi(0, 10, 0);
    a.bne(0, "wcslen_f");
    a.mr(21, 11);

    a.lis(11, static_cast<int32_t>(kScanBuf >> 16));
    a.addi(11, 11, 0x2010);
    a.Label("wcslen_b");
    a.lhz(10, 0, 11);
    a.addi(11, 11, -2);
    a.cmplwi(1, 10, 0);
    a.bne(1, "wcslen_b");
    a.mr(22, 11);

    // 7. Hot pairs & triples: LisMem (including rD==rA aliasing!), RlwDotBranch, RotateCmpBranch,
    //    AndiRcBranch, AluDotBranch, AddiPair, LoadCmpRegBranch, AddiCmpRegBranch, LfsFcmpBranch,
    //    LwzRlw, LwzMr, LwzLi, LwzAddi, AddiMem, LiStw, LiJump/MrJump/AddiJump.
    const int32_t g_hi = static_cast<int32_t>(kGlobals >> 16);
    a.lis(9, g_hi);
    a.lwz(8, 0x10, 9);
    a.lis(9, g_hi);
    a.lwz(9, 0x10, 9);  // rD == rA load aliasing!
    a.lis(10, g_hi);
    a.lhz(11, 0x14, 10);
    a.lis(10, g_hi);
    a.lbz(12, 0x16, 10);
    a.lis(10, g_hi);
    a.ld(23, 0x20, 10);
    a.lis(10, g_hi);
    a.lfs(5, 0x30, 10);
    a.lis(10, g_hi);
    a.lfd(6, 0x38, 10);
    a.lis(10, g_hi);
    a.stw(10, 0x40, 10);  // rD == rA store aliasing!
    a.lis(10, g_hi);
    a.std_(23, 0x48, 10);
    a.lis(10, g_hi);
    a.stfs(5, 0x50, 10);
    a.lis(10, g_hi);
    a.stfd(6, 0x58, 10);

    // RlwDotBranch (non-wrap + wrap), RotateCmpBranch, AndiRcBranch, AluDotBranch
    a.rlwinm(7, 8, 4, 24, 31, 1);  // rlwinm.
    a.beq(0, "skip_a");
    a.addi(14, 14, 3);
    a.Label("skip_a");
    a.rlwinm(7, 8, 8, 28, 3, 1);  // wrap rlwinm.
    a.bne(0, "skip_b");
    a.addi(14, 14, 5);
    a.Label("skip_b");
    a.rlwinm(7, 8, 0, 24, 31);
    a.cmplwi(2, 7, 0xBE);
    a.beq(2, "skip_c");
    a.addi(14, 14, 7);
    a.Label("skip_c");
    a.andi_(7, 8, 0x00FF);
    a.bne(0, "skip_d");
    a.addi(14, 14, 9);
    a.Label("skip_d");
    a.or_(7, 8, 8, 1);  // mr.
    a.bge(0, "skip_e");
    a.subf(7, 11, 8, 1);  // subf.
    a.beq(0, "skip_e");
    a.add(14, 14, 7);
    a.Label("skip_e");

    // AddiPair (with aliasing a1 == d0)
    a.li(6, 10);
    a.addi(6, 6, 25);
    a.addi(7, 6, -5);
    a.addi(8, 7, 13);

    // LoadCmpRegBranch (Swap=false & Swap=true) + AddiCmpRegBranch + LfsFcmpBranch
    a.lis(10, g_hi);
    a.lwz(7, 0x10, 10);
    a.cmplw(3, 7, 9);
    a.beq(3, "lcr_ok1");
    a.addi(14, 14, 101);
    a.Label("lcr_ok1");
    a.lwz(7, 0x10, 10);
    a.cmpw(4, 6, 7);  // Swap=true!
    a.bgt(4, "lcr_ok2");
    a.addi(14, 14, 202);
    a.Label("lcr_ok2");
    a.addi(6, 6, 1);
    a.cmplw(5, 6, 8);
    a.blt(5, "acr_ok");
    a.addi(14, 14, 303);
    a.Label("acr_ok");
    a.lfs(7, 0x30, 10);
    a.fcmpu(6, 7, 6);
    a.blt(6, "lfs_ok");
    a.addi(14, 14, 404);
    a.Label("lfs_ok");

    // LwzRlw, LwzMr (rS==rD & rS!=rD), LwzLi, LwzAddi, AddiMem (load & store), LiStw, Jumps
    a.lwz(6, 0x10, 10);
    a.rlwinm(6, 6, 8, 16, 31);
    a.lwz(7, 0x10, 10);
    a.mr(8, 7);
    a.lwz(7, 0x10, 10);
    a.li(9, 42);
    a.lwz(7, 0x10, 10);
    a.addi(7, 7, 5);
    a.addi(11, 10, 0x60);
    a.stw(7, 0, 11);
    a.addi(11, 10, 0x60);
    a.lwz(12, 0, 11);
    a.li(9, 0x1234);
    a.stw(9, 0x64, 10);
    a.add(14, 14, 12);
    a.li(3, 77);
    a.b("tail_jump_done");
    a.addi(14, 14, 999);
    a.Label("tail_jump_done");

    a.mtlr(25);
    a.blr();

    a.Label("test_bctr_helper");
    a.lwz(12, 16, 29);
    a.mtctr(12);
    a.bctr();
    a.Place(mem[f].base);

    ResetContext(ctx[f]);
    for (uint32_t r = 16; r <= 31; ++r)
      Gpr(ctx[f], r).u64 = (uint64_t{0xAA000000u + r} << 32) | (0x55000000u + r);
    ctx[f].r1.u64 = kStackTop;
    ctx[f].r29.u64 = kData;

    Vm vm(VmOptions{.fuse = f == 1});
    vm.RegisterHostFunction(kW5HostPc, host_add);
    REQUIRE(vm.Call(ctx[f], mem[f].base, kCode));
    if (f == 1) {
      fused_count = vm.stats().fused;
      indirect_misses = vm.stats().indirect_lookups;
    }
  }

  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(std::memcmp(mem[0].base, mem[1].base, GuestMemory::kSize) == 0);
  CHECK(fused_count >= 55);
  // Only 6 unique indirect targets (4 pic + bctr + host); PIC + return_cache avoid repeat misses.
  CHECK(indirect_misses <= 8);
}

TEST_CASE("Wave 5 fast-path and slow-path memory boundaries match unfused", "[ppc_vm]") {
  // Exercise Wave 5 memory super-ops (millicode, DwordBlock, CountedWordFillLoop,
  // CountedUpdateCopyLoop, ScanStepLoop, VecMem) on 0x82000000 RAM AND across the 0x7FC7FFE0 ->
  // 0x7FC80000 MMIO boundary slow path.
  constexpr uint32_t kHiBase = 0x82000000u;
  constexpr size_t kBufSize = 0x20000u;
  std::vector<uint8_t> buf[2];
  PPCContext ctx[2];

  for (int f = 0; f < 2; ++f) {
    buf[f].assign(kBufSize, 0);
    uint8_t* fake_base = buf[f].data() - kHiBase;
    auto put32 = [&](uint32_t ea, uint32_t v) {
      const uint32_t be = std::byteswap(v);
      std::memcpy(fake_base + ea, &be, 4);
    };
    auto put16 = [&](uint32_t ea, uint16_t v) {
      const uint16_t be = std::byteswap(v);
      std::memcpy(fake_base + ea, &be, 2);
    };

    const uint32_t kHiCode = kHiBase;
    const uint32_t kHiMilli = kHiBase + 0x2000u;
    const uint32_t kHiStack = kHiBase + 0x6000u;
    const uint32_t kHiFill = kHiBase + 0x8000u;
    const uint32_t kHiSrc = kHiBase + 0xA000u;
    const uint32_t kHiDst = kHiBase + 0xC000u;
    const uint32_t kHiScan = kHiBase + 0xE000u;

    for (uint32_t k = 0; k < 16; ++k) {
      put32(kHiSrc + 4 * k, std::bit_cast<uint32_t>(static_cast<float>(k) + 1.5f));
      put16(kHiScan + 2 * k, static_cast<uint16_t>(k + 1));
    }
    put16(kHiScan + 32, 0);

    ppcasm::Asm m(kHiMilli);
    m.Label("save28");
    for (uint32_t r = 28; r <= 31; ++r)
      m.std_(r, -static_cast<int32_t>((32 - r) * 8 + 8), 1);
    m.stw(12, -8, 1);
    m.blr();
    m.Label("rest28");
    for (uint32_t r = 28; r <= 31; ++r)
      m.ld(r, -static_cast<int32_t>((32 - r) * 8 + 8), 1);
    m.lwz(12, -8, 1);
    m.mtlr(12);
    m.blr();
    m.Place(fake_base);

    ppcasm::Asm a(kHiCode);
    a.mflr(12);
    a.Emit(18u << 26 | ((m.Address("save28") - a.pc()) & 0x03FFFFFC) | 1);
    a.stwu(1, -96, 1);

    // CountedWordFillLoop<4> at 0x82008000 (hits IsContiguousRam fast path!)
    a.mr(6, 26);
    a.lis(7, 0x1357);
    a.ori(7, 7, 0x9BDF);
    a.li(5, 16);
    a.mtctr(5);
    a.Label("hi_fill4");
    a.stw(7, 0, 6);
    a.stw(7, 4, 6);
    a.stw(7, 8, 6);
    a.stw(7, 12, 6);
    a.addi(6, 6, 16);
    a.bdnz("hi_fill4");

    // CountedUpdateCopyLoop (lfsu/stfsu) at 0x8200A000 -> 0x8200C000
    a.addi(6, 27, -4);
    a.addi(7, 28, -8);
    a.li(5, 16);
    a.mtctr(5);
    a.Label("hi_fpcopy");
    a.Emit(ppcasm::Asm::D(49, 1, 6, 4));
    a.Emit(ppcasm::Asm::D(53, 1, 7, 8));
    a.bdnz("hi_fpcopy");

    // ScanStepLoop at 0x8200E000
    a.mr(11, 29);
    a.Label("hi_scan");
    a.lhz(10, 0, 11);
    a.addi(11, 11, 2);
    a.cmplwi(0, 10, 0);
    a.bne(0, "hi_scan");
    a.mr(3, 11);

    // VecMem NEON lvx + stvx at 0x8200A000 -> 0x8200C200
    a.li(8, 0);
    a.lvx(4, 27, 8);
    a.li(8, 0x200);
    a.stvx(4, 28, 8);

    a.addi(1, 1, 96);
    a.Emit(18u << 26 | ((m.Address("rest28") - a.pc()) & 0x03FFFFFC));
    a.Place(fake_base);

    ResetContext(ctx[f]);
    ctx[f].r1.u64 = kHiStack;
    ctx[f].r26.u64 = kHiFill;
    ctx[f].r27.u64 = kHiSrc;
    ctx[f].r28.u64 = kHiDst;
    ctx[f].r29.u64 = kHiScan;
    ctx[f].r30.u64 = 0xDEADBEEF12345678ull;
    ctx[f].r31.u64 = 0xCAFEBABE87654321ull;
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(ctx[f], fake_base, kHiCode));
  }

  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(buf[0] == buf[1]);

  // Also exercise the slow path for addresses in [0x7FC00000, 0x7FC80000), where
  // (ea >> 22) == 0x1FF forces SlowLoad/SlowStore/slow super-ops while staying below MMIO.
  constexpr uint32_t kSlowBase = 0x7FC00000u;
  constexpr size_t kSlowSize = 0x10000u;
  std::vector<uint8_t> sbuf[2];
  PPCContext sctx[2];
  for (int f = 0; f < 2; ++f) {
    sbuf[f].assign(kSlowSize, 0);
    uint8_t* sbase = sbuf[f].data() - kSlowBase;
    for (uint32_t k = 0; k < 12; ++k) {
      const uint32_t be = std::byteswap(0x40000000u + k);
      std::memcpy(sbase + kSlowBase + 0x4000u + 4 * k, &be, 4);
      const uint16_t hbe = std::byteswap(static_cast<uint16_t>(k + 1));
      std::memcpy(sbase + kSlowBase + 0x6000u + 2 * k, &hbe, 2);
    }
    ppcasm::Asm a(kSlowBase);
    a.mflr(0);
    a.stw(0, -8, 1);
    a.stwu(1, -64, 1);
    // DwordBlock (4 std + 4 ld) on slow-path stack
    for (uint32_t r = 20; r <= 23; ++r)
      a.std_(r, static_cast<int32_t>(16 + (r - 20) * 8), 1);
    for (uint32_t r = 20; r <= 23; ++r)
      a.ld(r, static_cast<int32_t>(16 + (r - 20) * 8), 1);
    // CountedWordFillLoop<4>, CountedUpdateCopyLoop (lwzu/stwu), ScanStepLoop, VecMem on 0x7FC0xxxx
    a.mr(6, 26);
    a.li(7, 0x3344);
    a.li(5, 4);
    a.mtctr(5);
    a.Label("sfill");
    a.stw(7, 0, 6);
    a.stw(7, 4, 6);
    a.stw(7, 8, 6);
    a.stw(7, 12, 6);
    a.addi(6, 6, 16);
    a.bdnz("sfill");

    a.addi(6, 27, -4);
    a.addi(7, 28, -4);
    a.li(5, 8);
    a.mtctr(5);
    a.Label("scopy");
    a.lwzu(8, 4, 6);
    a.stwu(8, 4, 7);
    a.bdnz("scopy");

    a.mr(11, 29);
    a.Label("sscan");
    a.lhz(10, 0, 11);
    a.addi(11, 11, 2);
    a.cmplwi(0, 10, 0);
    a.bne(0, "sscan");

    a.li(8, 0);
    a.lvx(3, 27, 8);
    a.li(8, 0x100);
    a.stvx(3, 28, 8);

    a.addi(1, 1, 64);
    a.lwz(0, -8, 1);
    a.mtlr(0);
    a.blr();
    a.Place(sbase);

    ResetContext(sctx[f]);
    sctx[f].r1.u64 = kSlowBase + 0x2000u;
    sctx[f].r20.u64 = 0x1122334455667788ull;
    sctx[f].r21.u64 = 0x99AABBCCDDEEFF00ull;
    sctx[f].r22.u64 = 0x0102030405060708ull;
    sctx[f].r23.u64 = 0xF1F2F3F4F5F6F7F8ull;
    sctx[f].r26.u64 = kSlowBase + 0x3000u;
    sctx[f].r27.u64 = kSlowBase + 0x4000u;
    sctx[f].r28.u64 = kSlowBase + 0x5000u;
    sctx[f].r29.u64 = kSlowBase + 0x6000u;
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(sctx[f], sbase, kSlowBase));
  }
  const std::string sdiff = DiffContexts(sctx[1], sctx[0]);
  INFO(sdiff);
  CHECK(sdiff.empty());
  CHECK(sbuf[0] == sbuf[1]);
}

namespace {

/** Runs code at pc with fusion off (0) and on (1) from the same start state; returns fused stats.
 */
template <typename Setup>
uint64_t RunFusedAndUnfused(GuestMemory (&mem)[2], PPCContext (&ctx)[2], uint32_t pc, Setup setup) {
  uint64_t fused = 0;
  for (int f = 0; f < 2; ++f) {
    ResetContext(ctx[f]);
    setup(mem[f], ctx[f]);
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(ctx[f], mem[f].base, pc));
    if (f == 1)
      fused = vm.stats().fused;
  }
  return fused;
}

/** One random simple integer op or D-form load, the kinds a UopPair packs. */
void EmitRandomUop(ppcasm::Asm& a, Rng& rng, unsigned kind) {
  // r3..r12 and r14..r17 are scratch; r20/r21 are load bases nothing writes.
  static constexpr uint32_t kRegs[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17};
  const auto reg = [&] { return kRegs[rng.Next() % std::size(kRegs)]; };
  const uint32_t d = reg(), s = reg(), b = reg();
  const int32_t simm = static_cast<int32_t>(static_cast<int16_t>(rng.Next()));
  const uint32_t base = 20 + (rng.Next() & 1);
  const int32_t disp = static_cast<int32_t>(rng.Next() % 64) - 32;
  switch (kind) {
    case 0:
      a.add(d, s, b);
      break;
    case 1:
      a.subf(d, s, b);
      break;
    case 2:
      a.and_(d, s, b);
      break;
    case 3:
      a.or_(d, s, b);
      break;
    case 4:
      a.xor_(d, s, b);
      break;
    case 5: {
      const uint32_t mb = rng.Next() % 32, me = mb + rng.Next() % (32 - mb);
      a.rlwinm(d, s, rng.Next() % 32, mb, me);
      break;
    }
    case 6:
      (rng.Next() & 1) ? a.addis(d, s, simm) : a.addi(d, s, simm);
      break;
    case 7:
      (rng.Next() & 1) ? a.lis(d, simm) : a.li(d, simm);
      break;
    case 8:
      a.srawi(d, s, rng.Next() % 32);
      break;
    case 9:
      a.extsh(d, s);
      break;
    case 10:
      a.extsb(d, s);
      break;
    case 11:
      a.lwz(d, disp & ~3, base);
      break;
    case 12:
      a.lhz(d, disp & ~1, base);
      break;
    default:
      a.lbz(d, disp, base);
      break;
  }
}

}  // namespace

TEST_CASE("Wave 6 UopPair covers every kind pair with aliasing and matches unfused", "[ppc_vm]") {
  GuestMemory mem[2];
  PPCContext ctx[2];
  ppcasm::Asm a(kCode);
  Rng rng{0x6A09E667u};
  // Every ordered kind pair back to back, then a random tail so registers alias across pairs.
  for (unsigned k0 = 0; k0 < 14; ++k0)
    for (unsigned k1 = 0; k1 < 14; ++k1) {
      EmitRandomUop(a, rng, k0);
      EmitRandomUop(a, rng, k1);
    }
  for (int i = 0; i < 400; ++i)
    EmitRandomUop(a, rng, rng.Next() % 14);
  a.blr();
  const uint64_t fused = RunFusedAndUnfused(mem, ctx, kCode, [&](GuestMemory& m, PPCContext& c) {
    a.Place(m.base);
    Rng fill{0xBB67AE85u};
    for (uint32_t k = 0; k < 0x200; k += 4)
      m.Put32(kData + k, fill.Next());
    for (unsigned r : {3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 14u, 15u, 16u, 17u})
      Gpr(c, r).u64 = (uint64_t{fill.Next()} << 32) | fill.Next();
    c.r20.u64 = kData + 0x40;
    c.r21.u64 = kData + 0x140;
  });
  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(fused >= 250);
}

TEST_CASE("Wave 6 UopPair loads take the slow path in the MMIO window and match unfused",
          "[ppc_vm]") {
  // One host buffer for guest [0x7FBF0000, 0x7FC10000): below 0x7FC00000 is the fast path, above
  // it (ea >> 22) == 0x1FF sends loads down the slow path though it is plain RAM. Each half of a
  // load pair is routed there in turn, including a load whose base the first half loaded.
  constexpr uint32_t kLo = 0x7FBF0000u;
  constexpr uint32_t kFast = 0x7FBF8000u;
  constexpr uint32_t kSlow = 0x7FC04000u;
  std::vector<uint8_t> buf[2];
  PPCContext ctx[2];
  uint64_t fused = 0;
  for (int f = 0; f < 2; ++f) {
    buf[f].assign(0x20000u, 0);
    uint8_t* base = buf[f].data() - kLo;
    const auto put32 = [&](uint32_t ea, uint32_t v) {
      const uint32_t be = std::byteswap(v);
      std::memcpy(base + ea, &be, 4);
    };
    for (uint32_t k = 0; k < 64; ++k) {
      put32(kFast + 4 * k, 0x9E3779B9u * (k + 1));
      put32(kSlow + 4 * k, 0x7F4A7C15u * (k + 3));
    }
    put32(kFast + 0x100, kSlow + 8);  // a pointer into the slow window
    ppcasm::Asm a(kLo);
    a.lwz(5, 0, 22);  // slow ; fast
    a.lwz(6, 4, 20);
    a.lwz(7, 8, 20);  // fast ; slow
    a.lhz(8, 2, 22);
    a.lwz(9, 0x100, 20);  // fast ; slow through the pointer the first half loaded
    a.lbz(10, 3, 9);
    a.lbz(11, 5, 22);  // slow ; slow
    a.lwz(12, 12, 22);
    a.addi(14, 22, 16);  // ALU ; slow off the ALU result
    a.lhz(15, 6, 14);
    a.lwz(16, 20, 22);  // slow ; ALU
    a.xor_(17, 16, 5);
    a.blr();
    a.Place(base);
    ResetContext(ctx[f]);
    ctx[f].r20.u64 = kFast;
    ctx[f].r22.u64 = kSlow;
    Vm vm(VmOptions{.fuse = f == 1});
    REQUIRE(vm.Call(ctx[f], base, kLo));
    if (f == 1)
      fused = vm.stats().fused;
  }
  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(fused >= 6);
  CHECK(ctx[1].r10.u64 == ((0x7F4A7C15u * 5u) & 0xFF));
}

TEST_CASE("Wave 6 VecPair runs random VMX and VMX128 pairs and matches unfused", "[ppc_vm]") {
  GuestMemory mem[2];
  PPCContext ctx[2];
  ppcasm::Asm a(kCode);
  Rng rng{0x3C6EF372u};
  const auto vx = [&](uint32_t xo, uint32_t d, uint32_t va, uint32_t vb) {
    a.Emit(4u << 26 | d << 21 | va << 16 | vb << 11 | xo);
  };
  // vadduhm, vsubuhm, vaddshs, vsubshs, vslh, vsrah, vpkshus, vmrghh, vmrglh
  static constexpr uint32_t kVx[] = {64, 1088, 832, 1856, 324, 836, 270, 76, 332};
  a.li(8, 0x40);
  for (int i = 0; i < 600; ++i) {
    const uint32_t d = rng.Next() % 24, va = rng.Next() % 24, vb = rng.Next() % 24,
                   vc = rng.Next() % 24;
    switch (rng.Next() % 8) {
      case 0:
      case 1:
      case 2:
        vx(kVx[rng.Next() % std::size(kVx)], d, va, vb);
        break;
      case 3:
        vx(844, d, rng.Next() % 32, 0);  // vspltish, both signs of the 5 bit immediate
        break;
      case 4:
        (rng.Next() & 1) ? a.vperm(d, va, vb, vc) : a.vor(d, va, vb);
        break;
      case 5:
        a.vmaddfp(d, va, vc, vb);
        break;
      case 6:
        (rng.Next() & 1) ? a.lvx(d, 20, 8) : a.lvx(d, 0, 21);  // rA != 0 and rA == 0
        break;
      default:
        (rng.Next() & 1) ? a.stvx(d, 20, 8) : a.stvx(d, 0, 22);
        break;
    }
  }
  a.blr();
  const uint64_t fused = RunFusedAndUnfused(mem, ctx, kCode, [&](GuestMemory& m, PPCContext& c) {
    a.Place(m.base);
    Rng fill{0xA54FF53Au};
    for (uint32_t k = 0; k < 0x400; k += 4)
      m.Put32(kData + k, fill.Next());
    for (unsigned v = 0; v < 24; ++v)
      for (unsigned w = 0; w < 4; ++w)
        Vr(c, v).u32[w] =
            (w & 1) ? fill.Next() : std::bit_cast<uint32_t>(fill.Unit() * 8.0f - 4.0f);
    c.r20.u64 = kData;
    c.r21.u64 = kData + 0x123;  // lvx ignores the low four address bits
    c.r22.u64 = kData + 0x200;
    c.vscr.nj = (fill.Next() & 1) != 0;
  });
  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(std::memcmp(mem[0].base + kData, mem[1].base + kData, 0x400) == 0);
  CHECK(fused >= 150);
}

TEST_CASE("Wave 6 nop elision, fusion across a nop, and CTR delay loops match unfused",
          "[ppc_vm]") {
  GuestMemory mem[2];
  PPCContext ctx[2];
  ppcasm::Asm a(kCode);
  // addic. ; nop ; bne: the nop is dropped and AddicRcBranch fuses around it.
  a.li(3, 5);
  a.li(4, 0);
  a.Label("count");
  a.addi(4, 4, 3);
  a.addic_(3, 3, -1);
  a.nop();
  a.bne(0, "count");
  // A nop that is a branch target stays reachable.
  a.cmpwi(0, 4, 15);
  a.beq(0, "target");
  a.li(5, 99);
  a.Label("target");
  a.nop();
  a.addi(5, 5, 1);
  // Delay loop: priority hints and a nop closed by bdnz to its head; CTR high bits survive.
  a.mtctr(6);
  a.Label("delay");
  a.or_(31, 31, 31);
  a.or_(1, 1, 1);
  a.nop();
  a.or_(2, 2, 2);
  a.bdnz("delay");
  a.mfctr(7);
  // Not a delay loop: mr between different registers must still run each iteration.
  a.li(9, 4);
  a.mtctr(9);
  a.Label("notdelay");
  a.or_(30, 30, 30);
  a.mr(10, 11);
  a.addi(11, 11, 1);
  a.bdnz("notdelay");
  a.blr();
  const uint64_t fused = RunFusedAndUnfused(mem, ctx, kCode, [&](GuestMemory& m, PPCContext& c) {
    a.Place(m.base);
    c.r6.u64 = 0x0000000300000006ull;  // 6 iterations, high word kept
    c.r5.u64 = 7;
    c.r11.u64 = 40;
  });
  const std::string diff = DiffContexts(ctx[1], ctx[0]);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(fused >= 6);
  CHECK(ctx[1].r4.u64 == 15);
  CHECK(ctx[1].r5.u64 == 8);
  CHECK(ctx[1].r7.u64 == 0x0000000300000000ull);
  CHECK(ctx[1].r10.u64 == 43);

  // CTR whose low word is 0 runs 2^32 iterations, too many to compare against unfused: check
  // the drained value directly.
  PPCContext c;
  ResetContext(c);
  c.r6.u64 = 0x0000000500000000ull;
  a.Place(mem[1].base);
  Vm vm(VmOptions{.fuse = true});
  c.r3.u64 = 5;
  c.r11.u64 = 40;
  REQUIRE(vm.Call(c, mem[1].base, kCode));
  CHECK(c.r7.u64 == 0x0000000400000000ull);
}
