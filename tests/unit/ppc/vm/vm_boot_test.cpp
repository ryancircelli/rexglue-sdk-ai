/**
 * @file        tests/unit/ppc/vm/vm_boot_test.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// What booting a retail XEX needs from the VM: lazy decoding across calls, host thunks that return
// into guest code, guest threads that share translations, and the VMX/VMX128 ops retail code uses.
// Vector expectations are written from the AltiVec and VMX128 definitions in guest element order,
// not from the AOT builders the VM mirrors.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <new>
#include <thread>
#include <vector>

#include "ppc_asm.h"
#include "vm_test_util.h"

#include <rex/ppc/vm/vm_runtime_bridge.h>

using namespace vmtest;
using rex::ppc::vm::kVmExitAddress;
using rex::ppc::vm::Vm;
using rex::ppc::vm::VmOptions;

namespace {

constexpr uint32_t kCode = 0x00010000;
constexpr uint32_t kHostPc = 0x00030000;

void ResetContext(PPCContext& c) {
  std::memset(static_cast<void*>(&c), 0, sizeof(c));
  new (&c) PPCContext();
  c.lr = kVmExitAddress;
}

// Guest element i of a byte reversed register.
uint32_t& GW(PPCVRegister& v, int i) {
  return v.u32[3 - i];
}
uint16_t& GH(PPCVRegister& v, int i) {
  return v.u16[7 - i];
}
uint8_t& GB(PPCVRegister& v, int i) {
  return v.u8[15 - i];
}
float GF(PPCVRegister& v, int i) {
  return std::bit_cast<float>(GW(v, i));
}
void SetGF(PPCVRegister& v, int i, float f) {
  GW(v, i) = std::bit_cast<uint32_t>(f);
}

uint32_t Vx(uint32_t d, uint32_t a, uint32_t b, uint32_t xo) {
  return 4u << 26 | d << 21 | a << 16 | b << 11 | xo;
}
uint32_t Va(uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t xo) {
  return 4u << 26 | d << 21 | a << 16 | b << 11 | c << 6 | xo;
}
/** A VMX128 word: vD, vA and vB 0..127 split across the fields, xo the remaining bits. */
uint32_t Vx128(uint32_t op, uint32_t xo, uint32_t vd, uint32_t va, uint32_t vb) {
  return op << 26 | (vd & 31) << 21 | (va & 31) << 16 | (vb & 31) << 11 | ((va >> 6) & 1) << 10 |
         ((va >> 5) & 1) << 5 | ((vd >> 5) & 3) << 2 | ((vb >> 5) & 3) | xo;
}
/** VMX128 unary forms with an immediate in the vA field: vD, vB, imm. */
uint32_t Vx128Imm(uint32_t xo, uint32_t vd, uint32_t vb, uint32_t imm) {
  return 6u << 26 | (vd & 31) << 21 | (imm & 31) << 16 | (vb & 31) << 11 | ((vd >> 5) & 3) << 2 |
         ((vb >> 5) & 3) | xo;
}

/** Runs words then blr on ctx and returns whether the VM finished without a fault. */
bool RunWords(GuestMemory& mem, PPCContext& ctx, const std::vector<uint32_t>& words) {
  ppcasm::Asm a(kCode);
  for (uint32_t w : words)
    a.Emit(w);
  a.blr();
  a.Place(mem.base);
  Vm vm;
  return vm.Call(ctx, mem.base, kCode);
}

void HostDoubleAddOne(PPCContext& ctx, uint8_t*) {
  ctx.r3.u64 = ctx.r3.u64 * 2 + 1;
}

}  // namespace

TEST_CASE("Calls decode lazily: only reached functions are translated", "[ppc_vm]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  a.mflr(31);
  a.li(3, 1);
  a.bl("f1");
  a.lis(4, static_cast<int32_t>(kCode >> 16));
  const size_t load_f3 = a.words().size();
  a.ori(4, 4, 0);  // patched with f3 below
  a.mtctr(4);
  a.bctrl();
  a.mtlr(31);
  a.blr();
  a.Label("f1");
  a.addi(3, 3, 10);
  a.blr();
  a.Label("f2");  // never called
  a.addi(3, 3, 1000);
  a.blr();
  a.Label("f3");
  a.addi(3, 3, 100);
  a.blr();
  a.Patch(load_f3, a.Address("f3") & 0xFFFF);
  a.Place(mem.base);

  PPCContext ctx;
  ResetContext(ctx);
  Vm vm;
  REQUIRE(vm.Call(ctx, mem.base, kCode));
  CHECK(ctx.r3.u64 == 111);
  const auto entries = vm.EntryPcs();
  const auto has = [&](uint32_t pc) { return std::ranges::find(entries, pc) != entries.end(); };
  CHECK(has(kCode));
  CHECK(has(a.Address("f1")));
  CHECK(has(a.Address("f3")));
  CHECK_FALSE(has(a.Address("f2")));

  // A second call reuses every translation.
  const auto regions = vm.stats().regions;
  ResetContext(ctx);
  REQUIRE(vm.Call(ctx, mem.base, kCode));
  CHECK(ctx.r3.u64 == 111);
  CHECK(vm.stats().regions == regions);
}

TEST_CASE("Guest code calls a host function and resumes with its r3", "[ppc_vm]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  a.mflr(31);
  a.li(3, 20);
  a.bl_abs(kHostPc);
  a.addi(3, 3, 1);
  a.mtlr(31);
  a.blr();
  a.Place(mem.base);

  PPCContext ctx;
  ResetContext(ctx);
  Vm vm;
  vm.RegisterHostFunction(kHostPc, &HostDoubleAddOne);
  REQUIRE(vm.Call(ctx, mem.base, kCode));
  CHECK(ctx.r3.u64 == 42);  // (20 * 2 + 1) + 1
  CHECK(ctx.lr == kVmExitAddress);
}

TEST_CASE("Guest threads share one set of translations", "[ppc_vm]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  a.mflr(31);
  a.li(3, 0);
  a.li(4, 1000);
  a.mtctr(4);
  a.Label("loop");
  a.bl("step");
  a.bdnz("loop");
  a.mtlr(31);
  a.blr();
  a.Label("step");
  a.addi(3, 3, 3);
  a.blr();
  a.Place(mem.base);

  uint64_t solo_regions = 0;
  {
    Vm solo;
    PPCContext ctx;
    ResetContext(ctx);
    REQUIRE(solo.Call(ctx, mem.base, kCode));
    REQUIRE(ctx.r3.u64 == 3000);
    solo_regions = solo.stats().regions;
  }

  Vm vm;
  constexpr int kThreads = 4, kCalls = 200;
  std::atomic<int> wrong{0};
  const auto worker = [&] {
    PPCContext ctx;
    for (int i = 0; i < kCalls; ++i) {
      ResetContext(ctx);
      if (!vm.Call(ctx, mem.base, kCode) || ctx.r3.u64 != 3000)
        wrong.fetch_add(1);
    }
  };
  std::vector<std::thread> pool(kThreads);
  for (std::thread& t : pool)
    t = std::thread(worker);
  for (std::thread& t : pool)
    t.join();
  CHECK(wrong.load() == 0);
  CHECK(vm.stats().regions == solo_regions);
}

TEST_CASE("VMX integer ops follow guest element order", "[ppc_vm][vmx]") {
  GuestMemory mem;
  PPCContext ctx;
  ResetContext(ctx);
  PPCVRegister& A = Vr(ctx, 1);
  PPCVRegister& B = Vr(ctx, 2);
  const int16_t ah[8] = {0x7000, 1, -5, -32768, 100, 0, 0, 0};
  const int16_t bh[8] = {0x2000, 2, -6, -1, 200, 0, 0, 0};
  for (int i = 0; i < 8; ++i) {
    GH(A, i) = static_cast<uint16_t>(ah[i]);
    GH(B, i) = static_cast<uint16_t>(bh[i]);
  }
  REQUIRE(RunWords(mem, ctx, {Vx(3, 1, 2, 832)}));  // vaddshs v3,v1,v2
  PPCVRegister& D = Vr(ctx, 3);
  CHECK(GH(D, 0) == 0x7FFF);
  CHECK(GH(D, 1) == 3);
  CHECK(static_cast<int16_t>(GH(D, 2)) == -11);
  CHECK(static_cast<int16_t>(GH(D, 3)) == -32768);
  CHECK(GH(D, 4) == 300);
  CHECK(ctx.vscr.sat == 1);

  for (int i = 0; i < 16; ++i) {
    GB(A, i) = static_cast<uint8_t>(i);
    GB(B, i) = static_cast<uint8_t>(0x80 + i);
  }
  REQUIRE(RunWords(mem, ctx, {Vx(3, 1, 2, 12)}));  // vmrghb
  for (int i = 0; i < 8; ++i) {
    CHECK(GB(D, 2 * i) == i);
    CHECK(GB(D, 2 * i + 1) == 0x80 + i);
  }
  REQUIRE(RunWords(mem, ctx, {Va(3, 1, 2, 5, 44)}));  // vsldoi v3,v1,v2,5
  for (int i = 0; i < 16; ++i)
    CHECK(GB(D, i) == (i + 5 < 16 ? i + 5 : 0x80 + i + 5 - 16));

  Vr(ctx, 4).u64[0] = 0x00FF00FF00FF00FFull;
  Vr(ctx, 4).u64[1] = 0xFFFF0000FFFF0000ull;
  REQUIRE(RunWords(mem, ctx, {Va(3, 1, 2, 4, 42)}));  // vsel v3,v1,v2,v4
  for (int i = 0; i < 2; ++i)
    CHECK(D.u64[i] == ((A.u64[i] & ~Vr(ctx, 4).u64[i]) | (B.u64[i] & Vr(ctx, 4).u64[i])));

  for (int i = 0; i < 8; ++i) {
    GH(A, i) = static_cast<uint16_t>(i == 0 ? -1 : i == 1 ? 300 : i);
    GH(B, i) = static_cast<uint16_t>(10 + i);
  }
  ctx.vscr.sat = 0;
  REQUIRE(RunWords(mem, ctx, {Vx(3, 1, 2, 270)}));  // vpkshus: vA fills bytes 0-7
  CHECK(GB(D, 0) == 0);
  CHECK(GB(D, 1) == 255);
  CHECK(GB(D, 2) == 2);
  CHECK(GB(D, 8) == 10);
  CHECK(GB(D, 15) == 17);
  CHECK(ctx.vscr.sat == 1);

  GH(A, 0) = 1;
  GH(A, 1) = 1;
  GH(B, 0) = 3;
  GH(B, 1) = 17;                                    // only the low 4 bits count
  REQUIRE(RunWords(mem, ctx, {Vx(3, 1, 2, 324)}));  // vslh
  CHECK(GH(D, 0) == 8);
  CHECK(GH(D, 1) == 2);

  REQUIRE(RunWords(mem, ctx, {Vx(5, static_cast<uint32_t>(-3) & 31, 0, 844)}));  // vspltish v5,-3
  for (int i = 0; i < 8; ++i)
    CHECK(GH(Vr(ctx, 5), i) == 0xFFFD);

  // vavguw v10,v13,v12, the encoding Minecraft uses: (a + b + 1) >> 1 in 33 bits.
  const uint32_t aw[4] = {0xFFFFFFFF, 1, 0, 0x80000000};
  const uint32_t bw[4] = {0xFFFFFFFF, 2, 0, 0x80000001};
  for (int i = 0; i < 4; ++i) {
    GW(Vr(ctx, 13), i) = aw[i];
    GW(Vr(ctx, 12), i) = bw[i];
  }
  REQUIRE(RunWords(mem, ctx, {0x114D6482}));
  CHECK(GW(Vr(ctx, 10), 0) == 0xFFFFFFFF);
  CHECK(GW(Vr(ctx, 10), 1) == 2);
  CHECK(GW(Vr(ctx, 10), 2) == 0);
  CHECK(GW(Vr(ctx, 10), 3) == 0x80000001);
}

TEST_CASE("VMX128 permutes, splats and conversions decode their split fields", "[ppc_vm][vmx]") {
  GuestMemory mem;
  PPCContext ctx;
  ResetContext(ctx);
  PPCVRegister& A = Vr(ctx, 33);
  PPCVRegister& B = Vr(ctx, 100);
  for (int i = 0; i < 16; ++i) {
    GB(A, i) = static_cast<uint8_t>(i);
    GB(B, i) = static_cast<uint8_t>(0x80 + i);
  }
  // vsldoi128 v70,v33,v100,12
  REQUIRE(RunWords(mem, ctx, {Vx128(4, 0x10 | 12 << 6, 70, 33, 100)}));
  for (int i = 0; i < 16; ++i)
    CHECK(GB(Vr(ctx, 70), i) == (i + 12 < 16 ? i + 12 : 0x80 + i + 12 - 16));

  for (int i = 0; i < 4; ++i)
    GW(B, i) = 0x1000 + i;
  // vpermwi128 v5,v100,0xE4 then 0x4E: guest word i takes source word (perm >> (6 - 2i)) & 3.
  const auto permwi = [](uint32_t vd, uint32_t vb, uint32_t perm) {
    return 6u << 26 | (vd & 31) << 21 | (perm & 31) << 16 | (vb & 31) << 11 |
           ((perm >> 5) & 7) << 6 | ((vd >> 5) & 3) << 2 | ((vb >> 5) & 3) | 0x210;
  };
  REQUIRE(RunWords(mem, ctx, {permwi(5, 100, 0xE4)}));
  for (int i = 0; i < 4; ++i)
    CHECK(GW(Vr(ctx, 5), i) == 0x1000u + (3 - i));
  REQUIRE(RunWords(mem, ctx, {permwi(5, 100, 0x4E)}));
  CHECK(GW(Vr(ctx, 5), 0) == 0x1001);
  CHECK(GW(Vr(ctx, 5), 1) == 0x1000);
  CHECK(GW(Vr(ctx, 5), 2) == 0x1003);
  CHECK(GW(Vr(ctx, 5), 3) == 0x1002);

  // vrlimi128 v7,v100,mask 0b1010,rotate 1: rotate left one word, insert guest words 0 and 2.
  for (int i = 0; i < 4; ++i)
    GW(Vr(ctx, 7), i) = 0xAAAA0000u + i;
  REQUIRE(RunWords(mem, ctx,
                   {6u << 26 | 7u << 21 | 0b1010u << 16 | (100u & 31) << 11 | 1u << 6 |
                    ((100u >> 5) & 3) | 0x710}));
  CHECK(GW(Vr(ctx, 7), 0) == 0x1001);
  CHECK(GW(Vr(ctx, 7), 1) == 0xAAAA0001);
  CHECK(GW(Vr(ctx, 7), 2) == 0x1003);
  CHECK(GW(Vr(ctx, 7), 3) == 0xAAAA0003);

  REQUIRE(RunWords(mem, ctx, {Vx128Imm(0x770, 101, 0, static_cast<uint32_t>(-3))}));  // vspltisw128
  for (int i = 0; i < 4; ++i)
    CHECK(GW(Vr(ctx, 101), i) == 0xFFFFFFFD);
  REQUIRE(RunWords(mem, ctx, {Vx128Imm(0x730, 8, 100, 2)}));  // vspltw128 v8,v100,2
  for (int i = 0; i < 4; ++i)
    CHECK(GW(Vr(ctx, 8), i) == 0x1002);

  const int32_t ints[4] = {3, -4, 100, 7};
  for (int i = 0; i < 4; ++i)
    GW(B, i) = static_cast<uint32_t>(ints[i]);
  REQUIRE(RunWords(mem, ctx, {Vx128Imm(0x2B0, 9, 100, 1)}));  // vcsxwfp128 v9,v100,1
  CHECK(GF(Vr(ctx, 9), 0) == 1.5f);
  CHECK(GF(Vr(ctx, 9), 1) == -2.0f);
  CHECK(GF(Vr(ctx, 9), 2) == 50.0f);
  CHECK(GF(Vr(ctx, 9), 3) == 3.5f);

  SetGF(B, 0, 1.9f);
  SetGF(B, 1, -2.5f);
  SetGF(B, 2, 3e9f);
  SetGF(B, 3, -3e9f);
  ctx.vscr.sat = 0;
  REQUIRE(RunWords(mem, ctx, {Vx128Imm(0x230, 9, 100, 0)}));  // vcfpsxws128 v9,v100,0
  CHECK(GW(Vr(ctx, 9), 0) == 1);
  CHECK(static_cast<int32_t>(GW(Vr(ctx, 9), 1)) == -2);
  CHECK(GW(Vr(ctx, 9), 2) == 0x7FFFFFFF);
  CHECK(GW(Vr(ctx, 9), 3) == 0x80000000);
  CHECK(ctx.vscr.sat == 1);

  // vupkhsh128 is vupkhsb128 with vA = 0x60: sign extends guest halves 0-3 to words.
  const int16_t halves[8] = {-2, 3, -32768, 4, 9, 9, 9, 9};
  for (int i = 0; i < 8; ++i)
    GH(B, i) = static_cast<uint16_t>(halves[i]);
  REQUIRE(RunWords(mem, ctx, {Vx128(6, 0x380, 10, 0x60, 100)}));
  for (int i = 0; i < 4; ++i)
    CHECK(static_cast<int32_t>(GW(Vr(ctx, 10), i)) == halves[i]);
}

TEST_CASE("VMX128 compares, dot products and D3D unpack", "[ppc_vm][vmx]") {
  GuestMemory mem;
  PPCContext ctx;
  ResetContext(ctx);
  for (int i = 0; i < 4; ++i) {
    GW(Vr(ctx, 76), i) = 0x55 + i;
    GW(Vr(ctx, 101), i) = 0x55 + i;
  }
  REQUIRE(RunWords(mem, ctx, {Vx128(6, 0x240, 11, 76, 101)}));  // vcmpequw128. v11,v76,v101
  for (int i = 0; i < 4; ++i)
    CHECK(GW(Vr(ctx, 11), i) == 0xFFFFFFFF);
  CHECK(ctx.cr6.lt == 1);
  CHECK(ctx.cr6.eq == 0);
  GW(Vr(ctx, 101), 2) = 0;
  REQUIRE(RunWords(mem, ctx, {Vx128(6, 0x240, 11, 76, 101)}));
  CHECK(GW(Vr(ctx, 11), 2) == 0);
  CHECK(ctx.cr6.lt == 0);
  CHECK(ctx.cr6.eq == 0);

  for (int i = 0; i < 4; ++i) {
    SetGF(Vr(ctx, 40), i, static_cast<float>(i + 1));
    SetGF(Vr(ctx, 41), i, static_cast<float>(i + 5));
  }
  REQUIRE(RunWords(mem, ctx, {Vx128(5, 0x190, 42, 40, 41)}));  // vmsum3fp128
  for (int i = 0; i < 4; ++i)
    CHECK(GF(Vr(ctx, 42), i) == 38.0f);  // 1*5 + 2*6 + 3*7

  // vupkd3d128 D3DCOLOR: ARGB in guest word 3 becomes 1.0 + R, G, B, A in the mantissa.
  GW(Vr(ctx, 50), 3) = 0x80112233;
  REQUIRE(RunWords(mem, ctx, {Vx128Imm(0x7F0, 51, 50, 0)}));
  CHECK(GW(Vr(ctx, 51), 0) == 0x3F800011);
  CHECK(GW(Vr(ctx, 51), 1) == 0x3F800022);
  CHECK(GW(Vr(ctx, 51), 2) == 0x3F800033);
  CHECK(GW(Vr(ctx, 51), 3) == 0x3F800080);
  // vpkd3d128 D3DCOLOR, mask 0, shift 0: packing reads 3.0 + n / 2^22 (0x40400000 + n), not the
  // 1.0 bias unpacking writes, and puts x, y, z, w in R, G, B, A of guest word 3.
  const uint32_t rgba[4] = {0x11, 0x22, 0x33, 0x80};
  for (int i = 0; i < 4; ++i)
    GW(Vr(ctx, 51), i) = 0x40400000u + rgba[i];
  Vr(ctx, 52) = PPCVRegister{};
  REQUIRE(RunWords(mem, ctx,
                   {6u << 26 | (52u & 31) << 21 | (51u & 31) << 11 | ((52u >> 5) & 3) << 2 |
                    ((51u >> 5) & 3) | 0x610}));
  CHECK(GW(Vr(ctx, 52), 3) == 0x80112233);
}

TEST_CASE("A guest DLL import thunk jumps into the exporting module", "[ppc_vm][dll]") {
  // A loaded DLL's import of another guest module's export: the bridge rewrites the thunk record
  // (type 1 << 24 | ordinal, primary opcode 0) into the console loader's lis/ori/mtctr/bctr jump.
  constexpr uint32_t kExport = 0x00051230;  // in the exporting module
  constexpr uint32_t kThunk = 0x00040010;   // in the importing module
  GuestMemory mem;
  ppcasm::Asm callee(kExport);
  callee.li(3, 0xA1);
  callee.blr();
  callee.Place(mem.base);
  mem.Put32(kThunk, (1u << 24) | 0x199);
  CHECK_FALSE(Vm::CanLower((1u << 24) | 0x199));
  rex::ppc::vm::RuntimeBridge::WriteImportThunk(mem.base, kThunk, kExport);
  ppcasm::Asm caller(kCode);
  caller.mflr(31);
  caller.bl_abs(kThunk);
  caller.addi(3, 3, 1);
  caller.mtlr(31);
  caller.blr();
  caller.Place(mem.base);

  PPCContext ctx;
  ResetContext(ctx);
  Vm vm;
  REQUIRE(vm.Call(ctx, mem.base, kCode));
  CHECK(ctx.r3.u64 == 0xA2);
  CHECK(ctx.ctr.u32 == kExport);
  CHECK(vm.Faults().empty());
}
