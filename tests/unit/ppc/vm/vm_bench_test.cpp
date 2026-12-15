/**
 * @file        tests/unit/ppc/vm/vm_bench_test.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Six guest workloads, each as big-endian PowerPC machine code and as the C++ the recompiler
// emits for the same code. The VM (fused and unfused) must leave the same registers and memory
// as the AOT version. The hidden [bench] test times all three.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <new>
#include <vector>

#include "ppc_asm.h"
#include "vm_test_util.h"

using namespace vmtest;
using rex::ppc::vm::kVmExitAddress;
using rex::ppc::vm::Vm;
using rex::ppc::vm::VmOptions;

namespace {

constexpr uint32_t kCode = 0x00010000;

// Data layout shared by the workloads.
constexpr uint32_t kTable = 0x00800000;      // W2 lookup table, 1024 words
constexpr uint32_t kConsts = 0x00700000;     // W3 constants
constexpr uint32_t kMatrix = 0x00600000;     // W4 matrix rows
constexpr uint32_t kArrayA = 0x01000000;     // W2 structs, W4 input vectors
constexpr uint32_t kArrayB = 0x03000000;     // W2 output words, W4 output vectors
constexpr uint32_t kParticles = 0x05000000;  // W3 particles

// ------------------------------------------------------------------------------------------------
// W1: integer hash kernel (xorshift32 state, multiply, signed compare and branch).

void GuestHash(ppcasm::Asm& a) {
  a.lis(8, 0x0100);
  a.ori(8, 8, 0x0193);
  a.li(5, 0);
  a.li(10, 0);
  a.mtctr(3);
  a.Label("loop");
  a.rlwinm(6, 4, 13, 0, 18);
  a.xor_(4, 4, 6);
  a.rlwinm(6, 4, 15, 17, 31);
  a.xor_(4, 4, 6);
  a.rlwinm(6, 4, 5, 0, 26);
  a.xor_(4, 4, 6);
  a.mullw(7, 4, 8);
  a.add(5, 5, 7);
  a.cmpwi(6, 7, 0);
  a.bge(6, "skip");
  a.addi(10, 10, 1);
  a.Label("skip");
  a.bdnz("loop");
  a.blr();
}

REX_FUNC(AotHash) {
  ctx.r8.s64 = 16777216;
  ctx.r8.u64 = ctx.r8.u64 | 403;
  ctx.r5.s64 = 0;
  ctx.r10.s64 = 0;
  ctx.ctr.u64 = ctx.r3.u64;
loc_loop:
  ctx.r6.u64 = __builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 13) & 0xFFFFE000;
  ctx.r4.u64 = ctx.r4.u64 ^ ctx.r6.u64;
  ctx.r6.u64 = __builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 15) & 0x7FFF;
  ctx.r4.u64 = ctx.r4.u64 ^ ctx.r6.u64;
  ctx.r6.u64 = __builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 5) & 0xFFFFFFE0;
  ctx.r4.u64 = ctx.r4.u64 ^ ctx.r6.u64;
  ctx.r7.s64 = static_cast<i64>(ctx.r4.s32) * static_cast<i64>(ctx.r8.s32);
  ctx.r5.u64 = ctx.r5.u64 + ctx.r7.u64;
  ctx.cr6.Compare<i32>(ctx.r7.s32, 0, ctx.xer);
  if (!ctx.cr6.lt)
    goto loc_skip;
  ctx.r10.s64 = ctx.r10.s64 + 1;
loc_skip:
  --ctx.ctr.u64;
  if (ctx.ctr.u32 != 0)
    goto loc_loop;
  return;
}

void SetupHash(GuestMemory&, PPCContext& c, uint32_t n) {
  c.r3.u64 = n;
  c.r4.u64 = 0x12345678;
}

uint64_t CountHash(PPCContext& c, uint32_t n) {
  return 5 + 11ull * n + c.r10.u64 + 1;
}

// ------------------------------------------------------------------------------------------------
// W2: struct walk with a table gather, an output stream and a write back.

void GuestStructs(ppcasm::Asm& a) {
  a.mtctr(4);
  a.li(11, 0);
  a.Label("loop");
  a.lwz(6, 0, 3);
  a.lwz(7, 4, 3);
  a.lhz(8, 8, 3);
  a.lbz(9, 10, 3);
  a.add(6, 6, 7);
  a.rlwinm(6, 6, 3, 0, 31);
  a.xor_(6, 6, 8);
  a.rlwinm(10, 6, 2, 20, 29);
  a.lwzx(10, 10, 12);
  a.add(6, 6, 10);
  a.mullw(6, 6, 9);
  a.stwu(6, 4, 5);
  a.add(11, 11, 6);
  a.stw(11, 4, 3);
  a.addi(3, 3, 12);
  a.bdnz("loop");
  a.mr(3, 11);
  a.blr();
}

REX_FUNC(AotStructs) {
  u32 ea{};
  ctx.ctr.u64 = ctx.r4.u64;
  ctx.r11.s64 = 0;
loc_loop:
  ctx.r6.u64 = REX_LOAD_U32(ctx.r3.u32 + 0);
  ctx.r7.u64 = REX_LOAD_U32(ctx.r3.u32 + 4);
  ctx.r8.u64 = REX_LOAD_U16(ctx.r3.u32 + 8);
  ctx.r9.u64 = REX_LOAD_U8(ctx.r3.u32 + 10);
  ctx.r6.u64 = ctx.r6.u64 + ctx.r7.u64;
  ctx.r6.u64 = __builtin_rotateleft64(ctx.r6.u32 | (ctx.r6.u64 << 32), 3) & 0xFFFFFFFF;
  ctx.r6.u64 = ctx.r6.u64 ^ ctx.r8.u64;
  ctx.r10.u64 = __builtin_rotateleft64(ctx.r6.u32 | (ctx.r6.u64 << 32), 2) & 0xFFC;
  ctx.r10.u64 = REX_LOAD_U32(ctx.r10.u32 + ctx.r12.u32);
  ctx.r6.u64 = ctx.r6.u64 + ctx.r10.u64;
  ctx.r6.s64 = static_cast<i64>(ctx.r6.s32) * static_cast<i64>(ctx.r9.s32);
  ea = 4 + ctx.r5.u32;
  REX_STORE_U32(ea, ctx.r6.u32);
  ctx.r5.u32 = ea;
  ctx.r11.u64 = ctx.r11.u64 + ctx.r6.u64;
  REX_STORE_U32(ctx.r3.u32 + 4, ctx.r11.u32);
  ctx.r3.s64 = ctx.r3.s64 + 12;
  --ctx.ctr.u64;
  if (ctx.ctr.u32 != 0)
    goto loc_loop;
  ctx.r3.u64 = ctx.r11.u64 | ctx.r11.u64;
  return;
}

void SetupStructs(GuestMemory& m, PPCContext& c, uint32_t n) {
  Rng rng{0xC0FFEE};
  for (uint32_t i = 0; i < 1024; ++i)
    m.Put32(kTable + 4 * i, rng.Next());
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t p = kArrayA + 12 * i;
    m.Put32(p, rng.Next());
    m.Put32(p + 4, rng.Next());
    m.Put16(p + 8, static_cast<uint16_t>(rng.Next()));
    m.base[p + 10] = static_cast<uint8_t>(rng.Next());
    m.base[p + 11] = 0;
  }
  c.r3.u64 = kArrayA;
  c.r4.u64 = n;
  c.r5.u64 = kArrayB - 4;
  c.r12.u64 = kTable;
}

uint64_t CountStructs(PPCContext&, uint32_t n) {
  return 2 + 16ull * n + 2;
}

// ------------------------------------------------------------------------------------------------
// W3: scalar single precision particle step with a ground bounce.

void GuestParticles(ppcasm::Asm& a) {
  a.lfs(31, 0, 5);
  a.lfs(30, 4, 5);
  a.lfs(29, 8, 5);
  a.lfs(28, 12, 5);
  a.lfs(27, 16, 5);
  a.mtctr(4);
  a.li(10, 0);
  a.Label("loop");
  a.lfs(1, 0, 3);
  a.lfs(2, 4, 3);
  a.lfs(3, 8, 3);
  a.lfs(4, 12, 3);
  a.lfs(5, 16, 3);
  a.lfs(6, 20, 3);
  a.fmadds(5, 30, 31, 5);
  a.fmuls(4, 4, 29);
  a.fmuls(6, 6, 29);
  a.fmadds(1, 4, 31, 1);
  a.fmadds(2, 5, 31, 2);
  a.fmadds(3, 6, 31, 3);
  a.fcmpu(1, 2, 28);
  a.bge(1, "above");
  a.fneg(5, 5);
  a.fmuls(5, 5, 27);
  a.fsubs(2, 28, 2);
  a.addi(10, 10, 1);
  a.Label("above");
  a.stfs(1, 0, 3);
  a.stfs(2, 4, 3);
  a.stfs(3, 8, 3);
  a.stfs(4, 12, 3);
  a.stfs(5, 16, 3);
  a.stfs(6, 20, 3);
  a.addi(3, 3, 24);
  a.bdnz("loop");
  a.blr();
}

#define AOT_LFS(f, off, r)                    \
  temp.u32 = REX_LOAD_U32(ctx.r.u32 + (off)); \
  ctx.f.f64 = f64(temp.f32)
#define AOT_STFS(f, off, r)  \
  temp.f32 = f32(ctx.f.f64); \
  REX_STORE_U32(ctx.r.u32 + (off), temp.u32)

REX_FUNC(AotParticles) {
  PPCRegister temp{};
  ctx.fpscr.DisableFlushMode();
  AOT_LFS(f31, 0, r5);
  AOT_LFS(f30, 4, r5);
  AOT_LFS(f29, 8, r5);
  AOT_LFS(f28, 12, r5);
  AOT_LFS(f27, 16, r5);
  ctx.ctr.u64 = ctx.r4.u64;
  ctx.r10.s64 = 0;
loc_loop:
  AOT_LFS(f1, 0, r3);
  AOT_LFS(f2, 4, r3);
  AOT_LFS(f3, 8, r3);
  AOT_LFS(f4, 12, r3);
  AOT_LFS(f5, 16, r3);
  AOT_LFS(f6, 20, r3);
  ctx.f5.f64 = f64(f32(std::fma(ctx.f30.f64, ctx.f31.f64, ctx.f5.f64)));
  ctx.f4.f64 = f64(f32(ctx.f4.f64 * ctx.f29.f64));
  ctx.f6.f64 = f64(f32(ctx.f6.f64 * ctx.f29.f64));
  ctx.f1.f64 = f64(f32(std::fma(ctx.f4.f64, ctx.f31.f64, ctx.f1.f64)));
  ctx.f2.f64 = f64(f32(std::fma(ctx.f5.f64, ctx.f31.f64, ctx.f2.f64)));
  ctx.f3.f64 = f64(f32(std::fma(ctx.f6.f64, ctx.f31.f64, ctx.f3.f64)));
  ctx.cr1.Compare(ctx.f2.f64, ctx.f28.f64);
  if (!ctx.cr1.lt)
    goto loc_above;
  ctx.f5.u64 = ctx.f5.u64 ^ 0x8000000000000000;
  ctx.f5.f64 = f64(f32(ctx.f5.f64 * ctx.f27.f64));
  ctx.f2.f64 = f64(f32(ctx.f28.f64 - ctx.f2.f64));
  ctx.r10.s64 = ctx.r10.s64 + 1;
loc_above:
  AOT_STFS(f1, 0, r3);
  AOT_STFS(f2, 4, r3);
  AOT_STFS(f3, 8, r3);
  AOT_STFS(f4, 12, r3);
  AOT_STFS(f5, 16, r3);
  AOT_STFS(f6, 20, r3);
  ctx.r3.s64 = ctx.r3.s64 + 24;
  --ctx.ctr.u64;
  if (ctx.ctr.u32 != 0)
    goto loc_loop;
  return;
}

void SetupParticles(GuestMemory& m, PPCContext& c, uint32_t n) {
  m.PutF(kConsts + 0, 1.0f / 60.0f);
  m.PutF(kConsts + 4, -9.8f);
  m.PutF(kConsts + 8, 0.999f);
  m.PutF(kConsts + 12, 0.0f);
  m.PutF(kConsts + 16, 0.8f);
  Rng rng{0xBADF00D};
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t p = kParticles + 24 * i;
    m.PutF(p + 0, rng.Unit() * 20.0f - 10.0f);
    m.PutF(p + 4, rng.Unit() * 0.2f);
    m.PutF(p + 8, rng.Unit() * 20.0f - 10.0f);
    m.PutF(p + 12, rng.Unit() * 10.0f - 5.0f);
    m.PutF(p + 16, rng.Unit() * 10.0f - 5.0f);
    m.PutF(p + 20, rng.Unit() * 10.0f - 5.0f);
  }
  c.r3.u64 = kParticles;
  c.r4.u64 = n;
  c.r5.u64 = kConsts;
}

uint64_t CountParticles(PPCContext& c, uint32_t n) {
  return 7 + 22ull * n + 4 * c.r10.u64 + 1;
}

// ------------------------------------------------------------------------------------------------
// W4: VMX128 4x4 matrix times vector, splat and multiply add per column.

void GuestSkinning(ppcasm::Asm& a) {
  a.li(7, 0);
  a.lvx128(64, 6, 7);
  a.li(7, 16);
  a.lvx128(65, 6, 7);
  a.li(7, 32);
  a.lvx128(66, 6, 7);
  a.li(7, 48);
  a.lvx128(67, 6, 7);
  a.mtctr(4);
  a.li(7, 0);
  a.Label("loop");
  a.lvx(0, 3, 7);
  a.vspltw(1, 0, 0);
  a.vmulfp128(5, 64, 1);
  a.vspltw(2, 0, 1);
  a.vmaddfp128(5, 65, 2);
  a.vspltw(3, 0, 2);
  a.vmaddfp128(5, 66, 3);
  a.vspltw(4, 0, 3);
  a.vmaddfp128(5, 67, 4);
  a.stvx(5, 5, 7);
  a.addi(7, 7, 16);
  a.bdnz("loop");
  a.blr();
}

#define AOT_LVX(v, ra, rb)                                                                         \
  ea = (ctx.ra.u32 + ctx.rb.u32) & ~0xF;                                                           \
  simde_mm_store_si128((simde__m128i*)ctx.v.u8,                                                    \
                       simde_mm_shuffle_epi8(simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR(ea)), \
                                             simde_mm_load_si128((simde__m128i*)kVectorMaskL)))
#define AOT_STVX(v, ra, rb)                                                                \
  ea = (ctx.ra.u32 + ctx.rb.u32) & ~0xF;                                                   \
  simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(ea),                                    \
                       simde_mm_shuffle_epi8(simde_mm_load_si128((simde__m128i*)ctx.v.u8), \
                                             simde_mm_load_si128((simde__m128i*)kVectorMaskL)))
#define AOT_VSPLTW(d, s, perm)  \
  simde_mm_store_si128(         \
      (simde__m128i*)ctx.d.u32, \
      simde_mm_shuffle_epi32(simde_mm_load_si128((simde__m128i*)ctx.s.u32), perm))
#define AOT_VMADDFP128(d, a, b)                                                              \
  simde_mm_store_ps(ctx.d.f32, rex::ppc::simd::MultiplyAdd(                                  \
                                   simde_mm_load_ps(ctx.a.f32), simde_mm_load_ps(ctx.b.f32), \
                                   simde_mm_load_ps(ctx.d.f32), ctx.vscr.nj))

REX_FUNC(AotSkinning) {
  u32 ea{};
  ctx.r7.s64 = 0;
  AOT_LVX(v64, r6, r7);
  ctx.r7.s64 = 16;
  AOT_LVX(v65, r6, r7);
  ctx.r7.s64 = 32;
  AOT_LVX(v66, r6, r7);
  ctx.r7.s64 = 48;
  AOT_LVX(v67, r6, r7);
  ctx.ctr.u64 = ctx.r4.u64;
  ctx.r7.s64 = 0;
  ctx.fpscr.SetFlushMode(ctx.vscr.nj);
loc_loop:
  AOT_LVX(v0, r3, r7);
  AOT_VSPLTW(v1, v0, 0xFF);
  simde_mm_store_ps(ctx.v5.f32,
                    simde_mm_mul_ps(simde_mm_load_ps(ctx.v64.f32), simde_mm_load_ps(ctx.v1.f32)));
  AOT_VSPLTW(v2, v0, 0xAA);
  AOT_VMADDFP128(v5, v65, v2);
  AOT_VSPLTW(v3, v0, 0x55);
  AOT_VMADDFP128(v5, v66, v3);
  AOT_VSPLTW(v4, v0, 0x00);
  AOT_VMADDFP128(v5, v67, v4);
  AOT_STVX(v5, r5, r7);
  ctx.r7.s64 = ctx.r7.s64 + 16;
  --ctx.ctr.u64;
  if (ctx.ctr.u32 != 0)
    goto loc_loop;
  return;
}

void SetupSkinning(GuestMemory& m, PPCContext& c, uint32_t n) {
  Rng rng{0x5EED};
  for (uint32_t i = 0; i < 16; ++i)
    m.PutF(kMatrix + 4 * i, rng.Unit() * 2.0f - 1.0f);
  for (uint32_t i = 0; i < 4 * n; ++i)
    m.PutF(kArrayA + 4 * i, rng.Unit() * 200.0f - 100.0f);
  c.r3.u64 = kArrayA;
  c.r4.u64 = n;
  c.r5.u64 = kArrayB;
  c.r6.u64 = kMatrix;
}

uint64_t CountSkinning(PPCContext&, uint32_t n) {
  return 10 + 12ull * n + 1;
}

// ------------------------------------------------------------------------------------------------
// W5: call heavy integer code. A loop calls a small leaf through bl/blr from a function with the
// usual prologue and epilogue (mflr, register saves, stwu frame, restores, mtlr).

uint32_t g_w5_ret = 0;

void GuestCalls(ppcasm::Asm& a) {
  a.mflr(12);
  a.stw(12, -8, 1);
  a.stw(30, -16, 1);
  a.stw(31, -12, 1);
  a.stwu(1, -96, 1);
  a.li(30, 0);
  a.mr(31, 3);
  a.li(10, 0);
  a.Label("loop");
  a.mr(3, 30);
  a.mr(4, 31);
  a.bl("leaf");
  g_w5_ret = a.pc();
  a.mr(30, 3);
  a.addi(31, 31, -1);
  a.cmpwi(0, 31, 0);
  a.bne(0, "loop");
  a.mr(3, 30);
  a.addi(1, 1, 96);
  a.lwz(12, -8, 1);
  a.lwz(30, -16, 1);
  a.lwz(31, -12, 1);
  a.mtlr(12);
  a.blr();
  a.Label("leaf");
  a.rlwinm(5, 4, 3, 0, 28);
  a.xor_(3, 3, 5);
  a.srawi(6, 3, 5);
  a.add(3, 3, 6);
  a.cmpw(7, 3, 4);
  a.bge(7, "ret");
  a.addi(10, 10, 1);
  a.add(3, 3, 4);
  a.Label("ret");
  a.blr();
}

// Shipping code calls every guest function through a weak symbol, which is never inlined.
__attribute__((noinline)) REX_FUNC(AotLeaf) {
  ctx.r5.u64 = __builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 3) & 0xFFFFFFF8;
  ctx.r3.u64 = ctx.r3.u64 ^ ctx.r5.u64;
  ctx.xer.ca = (ctx.r3.s32 < 0) & ((ctx.r3.u32 & 0x1F) != 0);
  ctx.r6.s64 = ctx.r3.s32 >> 5;
  ctx.r3.u64 = ctx.r3.u64 + ctx.r6.u64;
  ctx.cr7.Compare<i32>(ctx.r3.s32, ctx.r4.s32, ctx.xer);
  if (!ctx.cr7.lt)
    goto loc_ret;
  ctx.r10.s64 = ctx.r10.s64 + 1;
  ctx.r3.u64 = ctx.r3.u64 + ctx.r4.u64;
loc_ret:
  return;
}

REX_FUNC(AotCalls) {
  u32 ea{};
  ctx.r12.u64 = ctx.lr;
  REX_STORE_U32(ctx.r1.u32 + -8, ctx.r12.u32);
  REX_STORE_U32(ctx.r1.u32 + -16, ctx.r30.u32);
  REX_STORE_U32(ctx.r1.u32 + -12, ctx.r31.u32);
  ea = -96 + ctx.r1.u32;
  REX_STORE_U32(ea, ctx.r1.u32);
  ctx.r1.u32 = ea;
  ctx.r30.s64 = 0;
  ctx.r31.u64 = ctx.r3.u64 | ctx.r3.u64;
  ctx.r10.s64 = 0;
loc_loop:
  ctx.r3.u64 = ctx.r30.u64 | ctx.r30.u64;
  ctx.r4.u64 = ctx.r31.u64 | ctx.r31.u64;
  ctx.lr = g_w5_ret;
  AotLeaf(ctx, base);
  ctx.r30.u64 = ctx.r3.u64 | ctx.r3.u64;
  ctx.r31.s64 = ctx.r31.s64 + -1;
  ctx.cr0.Compare<i32>(ctx.r31.s32, 0, ctx.xer);
  if (!ctx.cr0.eq)
    goto loc_loop;
  ctx.r3.u64 = ctx.r30.u64 | ctx.r30.u64;
  ctx.r1.s64 = ctx.r1.s64 + 96;
  ctx.r12.u64 = REX_LOAD_U32(ctx.r1.u32 + -8);
  ctx.r30.u64 = REX_LOAD_U32(ctx.r1.u32 + -16);
  ctx.r31.u64 = REX_LOAD_U32(ctx.r1.u32 + -12);
  ctx.lr = ctx.r12.u64;
  return;
}

void SetupCalls(GuestMemory&, PPCContext& c, uint32_t n) {
  c.r1.u64 = 0x07F00000;
  c.r3.u64 = n;
  c.r30.u64 = 0x3030;
  c.r31.u64 = 0x3131;
}

uint64_t CountCalls(PPCContext& c, uint32_t n) {
  return 8 + 14ull * n + 2 * c.r10.u64 + 7;
}

// ------------------------------------------------------------------------------------------------
// W6: byte string hashing (FNV-1a over a pool of zero terminated strings), lbzu walk, compare and
// branch on the terminator, one output word per string.

uint64_t g_w6_bytes = 0;

void GuestStrings(ppcasm::Asm& a) {
  a.lis(8, 0x0100);
  a.ori(8, 8, 0x0193);
  a.mtctr(4);
  a.addi(3, 3, -1);
  a.Label("outer");
  a.lis(6, 0x811C);
  a.ori(6, 6, 0x9DC5);
  a.Label("inner");
  a.lbzu(7, 1, 3);
  a.cmplwi(0, 7, 0);
  a.beq(0, "done");
  a.xor_(6, 6, 7);
  a.mullw(6, 6, 8);
  a.b("inner");
  a.Label("done");
  a.stwu(6, 4, 5);
  a.bdnz("outer");
  a.blr();
}

REX_FUNC(AotStrings) {
  u32 ea{};
  ctx.r8.s64 = 16777216;
  ctx.r8.u64 = ctx.r8.u64 | 403;
  ctx.ctr.u64 = ctx.r4.u64;
  ctx.r3.s64 = ctx.r3.s64 + -1;
loc_outer:
  ctx.r6.s64 = -2128871424;
  ctx.r6.u64 = ctx.r6.u64 | 40389;
loc_inner:
  ea = 1 + ctx.r3.u32;
  ctx.r7.u64 = REX_LOAD_U8(ea);
  ctx.r3.u32 = ea;
  ctx.cr0.Compare<u32>(ctx.r7.u32, 0, ctx.xer);
  if (ctx.cr0.eq)
    goto loc_done;
  ctx.r6.u64 = ctx.r6.u64 ^ ctx.r7.u64;
  ctx.r6.s64 = static_cast<i64>(ctx.r6.s32) * static_cast<i64>(ctx.r8.s32);
  goto loc_inner;
loc_done:
  ea = 4 + ctx.r5.u32;
  REX_STORE_U32(ea, ctx.r6.u32);
  ctx.r5.u32 = ea;
  --ctx.ctr.u64;
  if (ctx.ctr.u32 != 0)
    goto loc_outer;
  return;
}

void SetupStrings(GuestMemory& m, PPCContext& c, uint32_t n) {
  Rng rng{0x57A1};
  uint32_t p = kArrayA;
  g_w6_bytes = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t len = 4 + rng.Next() % 37;
    for (uint32_t k = 0; k < len; ++k)
      m.base[p++] = static_cast<uint8_t>('a' + rng.Next() % 26);
    m.base[p++] = 0;
    g_w6_bytes += len;
  }
  c.r3.u64 = kArrayA;
  c.r4.u64 = n;
  c.r5.u64 = kArrayB - 4;
}

uint64_t CountStrings(PPCContext&, uint32_t n) {
  return 4 + 7ull * n + 6 * g_w6_bytes + 1;
}

// ------------------------------------------------------------------------------------------------

struct Workload {
  const char* name;
  uint32_t full_n;
  void (*guest)(ppcasm::Asm&);
  PPCFunc* aot;
  void (*setup)(GuestMemory&, PPCContext&, uint32_t);
  uint64_t (*count)(PPCContext&, uint32_t);
};

const Workload kWorkloads[] = {
    {"W1 integer hash kernel", 10'000'000, &GuestHash, &AotHash, &SetupHash, &CountHash},
    {"W2 struct walk + gather", 1'000'000, &GuestStructs, &AotStructs, &SetupStructs,
     &CountStructs},
    {"W3 scalar FPU particles", 1'000'000, &GuestParticles, &AotParticles, &SetupParticles,
     &CountParticles},
    {"W4 VMX128 4x4 skinning", 1'000'000, &GuestSkinning, &AotSkinning, &SetupSkinning,
     &CountSkinning},
    {"W5 call heavy integer", 5'000'000, &GuestCalls, &AotCalls, &SetupCalls, &CountCalls},
    {"W6 byte string hashing", 1'000'000, &GuestStrings, &AotStrings, &SetupStrings, &CountStrings},
};

struct Run {
  GuestMemory mem;
  PPCContext ctx;
};

void Prepare(Run& r, const Workload& w, uint32_t n) {
  std::memset(static_cast<void*>(&r.ctx), 0, sizeof(r.ctx));
  new (&r.ctx) PPCContext();
  ppcasm::Asm a(kCode);
  w.guest(a);
  a.Place(r.mem.base);
  w.setup(r.mem, r.ctx, n);
  r.ctx.lr = kVmExitAddress;
  // A live, clear stop flag as on a kernel thread, so the VM's loop edge checks are timed too.
  static const std::atomic<bool> kNoStop{false};
  r.ctx.stop_requested = &kNoStop;
}

double TimeMs(const std::function<void()>& fn) {
  const auto t0 = std::chrono::steady_clock::now();
  fn();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void RunAot(Run& r, const Workload& w) {
  w.aot(r.ctx, r.mem.base);
}

bool RunVm(Vm& vm, Run& r) {
  return vm.Call(r.ctx, r.mem.base, kCode);
}

void CheckSame(Run& vm_run, Run& aot_run) {
  const std::string diff = DiffContexts(vm_run.ctx, aot_run.ctx);
  INFO(diff);
  CHECK(diff.empty());
  CHECK(std::memcmp(vm_run.mem.base, aot_run.mem.base, GuestMemory::kSize) == 0);
}

}  // namespace

TEST_CASE("VM matches AOT bit for bit on the bench workloads", "[ppc_vm]") {
  for (const auto& w : kWorkloads) {
    for (bool fuse : {false, true}) {
      DYNAMIC_SECTION(w.name << (fuse ? " fused" : " unfused")) {
        const uint32_t n = 20000;
        Run vm_run, aot_run;
        Prepare(vm_run, w, n);
        Prepare(aot_run, w, n);
        Vm vm(VmOptions{.fuse = fuse});
        REQUIRE(RunVm(vm, vm_run));
        RunAot(aot_run, w);
        CheckSame(vm_run, aot_run);
        if (fuse)
          CHECK(vm.stats().fused > 0);
      }
    }
  }
}

TEST_CASE("VM vs AOT throughput on Apple Silicon", "[.][bench]") {
  constexpr int kRepeats = 5;
  std::printf(
      "\n| Workload | Guest insns | AOT ms | AOT MIPS | VM unfused ms | MIPS | x AOT | "
      "VM fused ms | MIPS | x AOT | Fused ops/insn |\n");
  std::printf("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n");
  for (const auto& w : kWorkloads) {
    const uint32_t n = w.full_n;
    Run aot_run, vm_run;
    double aot_ms = 1e30, vm_ms[2] = {1e30, 1e30};
    uint64_t insns = 0;
    double ops_per_insn = 0;
    for (int rep = 0; rep < kRepeats; ++rep) {
      Prepare(aot_run, w, n);
      aot_ms = std::min(aot_ms, TimeMs([&] { RunAot(aot_run, w); }));
      insns = w.count(aot_run.ctx, n);
    }
    for (bool fuse : {false, true}) {
      Vm vm(VmOptions{.fuse = fuse});
      for (int rep = 0; rep < kRepeats; ++rep) {
        Prepare(vm_run, w, n);
        bool ok = true;
        vm_ms[fuse] = std::min(vm_ms[fuse], TimeMs([&] { ok = RunVm(vm, vm_run); }));
        REQUIRE(ok);
      }
      INFO(w.name << (fuse ? " fused" : " unfused"));
      CheckSame(vm_run, aot_run);
      if (fuse)
        ops_per_insn = double(vm.stats().vm_insns) / double(vm.stats().guest_insns);
    }
    auto mips = [&](double ms) { return double(insns) / (ms * 1000.0); };
    std::printf("| %s | %llu | %.2f | %.0f | %.2f | %.0f | %.2fx | %.2f | %.0f | %.2fx | %.2f |\n",
                w.name, (unsigned long long)insns, aot_ms, mips(aot_ms), vm_ms[0], mips(vm_ms[0]),
                vm_ms[0] / aot_ms, vm_ms[1], mips(vm_ms[1]), vm_ms[1] / aot_ms, ops_per_insn);
  }
}
