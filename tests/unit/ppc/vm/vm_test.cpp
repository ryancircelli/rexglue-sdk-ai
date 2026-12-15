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
