/**
 * @file        tests/unit/codegen/flush_mode_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"
#include "ppc_words.h"

#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <rex/ppc/context.h>
#include <rex/ppc/fpu.h>
#include <rex/ppc/vmx.h>

#include "codegen/codegen_context.h"
#include "codegen/codegen_writer.h"
#include "codegen/module_stub.h"

namespace fs = std::filesystem;
using namespace rex::codegen;

namespace {

using rex::test::Encode;

constexpr u32 kBase = 0x82000000;
constexpr u32 kVaddfp = 0x1020180A;
constexpr u32 kVsubfp = 0x1040184A;
constexpr u32 kMtvscr = 0x10001644;
constexpr u32 kFadd = 0xFC22182A;
constexpr u32 kLfsF1 = 0xC0230000;
constexpr u32 kStfsF1 = 0xD0230004;
constexpr u32 kBlr = 0x4E800020;
constexpr u32 kNop = 0x60000000;
constexpr u32 kBeqSkipOne = 0x41820008;
constexpr u32 kBeqSkipTwo = 0x4182000C;
constexpr u32 kBneBackTwo = 0x4082FFF8;
constexpr std::string_view kDisable = "DisableFlushMode();";
constexpr std::string_view kSet = "ctx.fpscr.SetFlushMode(ctx.vscr.nj);";

std::string EmitFunction(std::string_view name, std::initializer_list<u32> words,
                         bool fpcr_sticky_ftz = false) {
  const rex::test::TempFolder folder(std::string("rexglue_flush_mode_") + std::string(name) + "_");
  const fs::path& root = folder.path;
  const std::vector<u8> data = Encode(words);
  StubModule module;
  module.Load(kBase, data.data(), data.size());

  RecompilerConfig config;
  config.project_name = "testproj";
  config.out_directory_path = "generated";
  config.fpcr_sticky_ftz = fpcr_sticky_ftz;
  CodegenContext ctx = CodegenContext::Create(BinaryView::FromModule(module), std::move(config));
  ctx.SetConfigDir(root);
  ctx.GetAnalysisState().format = "xex";
  ctx.GetAnalysisState().load_address = kBase;
  ctx.GetAnalysisState().entry_point = kBase;
  ctx.GetAnalysisState().image_size = static_cast<u32>(data.size());
  const u32 size = static_cast<u32>(data.size());
  auto* node = ctx.graph.AddFunction(kBase, size, FunctionAuthority::kDiscovered, true);
  REQUIRE(node != nullptr);
  node->Discover({{kBase, size}}, {}, {});
  node->Seal();

  CodegenWriter writer(ctx);
  REQUIRE(writer.Write(false));
  std::ifstream in(root / "generated" / "testproj_recomp.0.cpp", std::ios::binary);
  std::string code{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  return code;
}

size_t Count(const std::string& text, std::string_view needle) {
  size_t count = 0;
  for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) {
    ++count;
  }
  return count;
}

}  // namespace

REX_TEST_CASE("a run of vector float operations sets the host flush mode once from VSCR NJ",
              "[codegen][flush]") {
  const std::string code = EmitFunction("run", {kVaddfp, kVsubfp, kBlr});
  CHECK(Count(code, kSet) == 1);
  CHECK(Count(code, "EnableFlushMode") == 0);
}

REX_TEST_CASE("a vector float operation after a scalar one sets the host flush mode from VSCR NJ",
              "[codegen][flush]") {
  const std::string code = EmitFunction("scalar_then_vector", {kFadd, kVaddfp, kBlr});
  const size_t disable = code.find("DisableFlushMode");
  const size_t set = code.find(kSet);
  CHECK(disable != std::string::npos);
  CHECK(set != std::string::npos);
  CHECK(disable < set);
  CHECK(Count(code, kSet) == 1);
}

REX_TEST_CASE("a scalar operation after a vector float one turns the host flush mode off",
              "[codegen][flush]") {
  const std::string code = EmitFunction("vector_then_scalar", {kVaddfp, kFadd, kBlr});
  const size_t set = code.find(kSet);
  const size_t disable = code.find("DisableFlushModeUnconditional");
  CHECK(set != std::string::npos);
  CHECK(disable != std::string::npos);
  CHECK(set < disable);
}

REX_TEST_CASE("mtvscr between vector float operations applies the new NJ bit to the host",
              "[codegen][flush]") {
  const std::string code = EmitFunction("mtvscr_vector", {kVaddfp, kMtvscr, kVsubfp, kBlr});
  CHECK(Count(code, kSet) == 2);
  const size_t store = code.find("ctx.vscr.Write(");
  const size_t second = code.find(kSet, code.find(kSet) + 1);
  CHECK(store != std::string::npos);
  CHECK(store < second);
}

REX_TEST_CASE("mtvscr between scalar operations leaves the host flush mode alone",
              "[codegen][flush]") {
  const std::string code = EmitFunction("mtvscr_scalar", {kFadd, kMtvscr, kFadd, kBlr});
  CHECK(Count(code, kSet) == 0);
  CHECK(Count(code, "EnableFlushMode") == 0);
}

REX_TEST_CASE("a label reached only from vector paths keeps the host flush mode",
              "[codegen][flush]") {
  const std::string code =
      EmitFunction("join_vector", {kVaddfp, kBeqSkipOne, kVsubfp, kVaddfp, kBlr});
  CHECK(Count(code, kSet) == 1);
}

REX_TEST_CASE("a label reached from a scalar path and a vector path checks the host flush mode",
              "[codegen][flush]") {
  const std::string code =
      EmitFunction("join_mixed", {kFadd, kBeqSkipTwo, kVaddfp, kNop, kVsubfp, kBlr});
  CHECK(Count(code, kSet) == 2);
}

REX_TEST_CASE("a label reached by a back edge in another mode is not assumed to match",
              "[codegen][flush]") {
  const std::string code = EmitFunction("join_loop", {kFadd, kFadd, kVaddfp, kBneBackTwo, kBlr});
  CHECK(Count(code, kDisable) == 2);
}

REX_TEST_CASE("sticky FTZ keeps FPCR uniform across VMX and scalar FPU loops",
              "[codegen][flush]") {
  // Mixed VMX + scalar FPU loop: sticky FTZ emits one SetFlushMode and zero DisableFlushMode.
  const std::string seq = EmitFunction("sticky_seq", {kVaddfp, kFadd, kVsubfp, kBlr}, true);
  CHECK(Count(seq, kSet) == 1);
  CHECK(Count(seq, "DisableFlushMode") == 0);

  const std::string loop =
      EmitFunction("sticky_loop", {kVaddfp, kFadd, kVsubfp, kBneBackTwo, kBlr}, true);
  CHECK(Count(loop, kSet) == 1);
  CHECK(Count(loop, "DisableFlushMode") == 0);
}

REX_TEST_CASE("sticky FTZ still updates host flush mode on mtvscr", "[codegen][flush]") {
  const std::string code = EmitFunction("sticky_mtvscr", {kFadd, kMtvscr, kFadd, kBlr}, true);
  CHECK(Count(code, kSet) == 1);
  CHECK(Count(code, "DisableFlushMode") == 0);
}

REX_TEST_CASE("sticky FTZ loads and stores singles without flushing their bits",
              "[codegen][flush]") {
  // The host can still flush denormals here, so lfs and stfs must not convert through it.
  const std::string code =
      EmitFunction("sticky_single_copy", {kVaddfp, kLfsF1, kStfsF1, kBlr}, true);
  CHECK(Count(code, "DisableFlushMode") == 0);
  CHECK(Count(code, "= rex::ppc::SingleToDouble(") == 1);
  CHECK(Count(code, "= rex::ppc::DoubleToSingle(") == 1);
}

REX_TEST_CASE("SingleToDouble and DoubleToSingle preserve exact bits under FTZ across rounding modes",
              "[codegen][fpu][ppc]") {
  struct RestoreCSR {
    u32 saved = rex::ppc::FPSCRPlatform::GetCSR();
    ~RestoreCSR() { rex::ppc::FPSCRPlatform::SetCSR(saved); }
  } restore;

  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR();

  for (const bool ftz : {false, true}) {
    fpscr.SetFlushMode(ftz);
    fpscr.StoreToHost(rex::ppc::kRoundNearest);

    // Exhaustive edge patterns: zero, signed zero, denormals, +/-FLT_MIN boundary, normals, inf.
    const u32 patterns[] = {
        0x00000000u, 0x80000000u, 0x00000001u, 0x00000019u, 0x000000FFu, 0x00012345u,
        0x007FFFFEu, 0x007FFFFFu, 0x80000001u, 0x8000002Au, 0x807FFFFFu, 0x00800000u,
        0x80800000u, 0x00800001u, 0x80800001u, 0x3F800000u, 0xBF800000u, 0x7F7FFFFFu,
        0xFF7FFFFFu, 0x7F800000u, 0xFF800000u,
    };
    for (const u32 bits : patterns) {
      const volatile u32 in = bits;
      const f64 widened = rex::ppc::SingleToDouble(in);
      CHECK(rex::ppc::DoubleToSingle(widened) == bits);
    }

    // Carry from largest denormal into smallest normal under RNE vs RTZ.
    const volatile f64 just_below_min = 0x1p-126 - 0x1p-151;
    CHECK(rex::ppc::DoubleToSingle(just_below_min) == 0x00800000u);
    CHECK(rex::ppc::DoubleToSingle(-just_below_min) == 0x80800000u);

    // Halfway rounding to even.
    const volatile f64 one_and_half = 0x1p-149 * 1.5;
    const volatile f64 two_and_half = 0x1p-149 * 2.5;
    const volatile f64 neg_half = -0x1p-150;
    CHECK(rex::ppc::DoubleToSingle(one_and_half) == 2u);
    CHECK(rex::ppc::DoubleToSingle(two_and_half) == 2u);
    CHECK(rex::ppc::DoubleToSingle(neg_half) == 0x80000000u);

    // Directed rounding modes including tiny double subnormal under host FTZ.
    const volatile f64 tiny_pos_sub = std::bit_cast<f64>(u64{1});
    const volatile f64 tiny_neg_sub = std::bit_cast<f64>(u64{0x8000000000000001ull});

    fpscr.StoreToHost(rex::ppc::kRoundTowardZero);
    CHECK(rex::ppc::DoubleToSingle(just_below_min) == 0x007FFFFFu);
    CHECK(rex::ppc::DoubleToSingle(tiny_pos_sub) == 0x00000000u);
    CHECK(rex::ppc::DoubleToSingle(tiny_neg_sub) == 0x80000000u);

    fpscr.StoreToHost(rex::ppc::kRoundUp);
    CHECK(rex::ppc::DoubleToSingle(just_below_min) == 0x00800000u);
    CHECK(rex::ppc::DoubleToSingle(tiny_pos_sub) == 0x00000001u);
    CHECK(rex::ppc::DoubleToSingle(tiny_neg_sub) == 0x80000000u);

    fpscr.StoreToHost(rex::ppc::kRoundDown);
    CHECK(rex::ppc::DoubleToSingle(-just_below_min) == 0x80800000u);
    CHECK(rex::ppc::DoubleToSingle(tiny_pos_sub) == 0x00000000u);
    CHECK(rex::ppc::DoubleToSingle(tiny_neg_sub) == 0x80000001u);
  }
}

REX_TEST_CASE("FloatToInt helpers and quiet CRRegister::Compare match PPC semantics",
              "[codegen][fpu][ppc]") {
  const f64 qnan = std::numeric_limits<f64>::quiet_NaN();
  const f64 inf = std::numeric_limits<f64>::infinity();

  CHECK(rex::ppc::FloatToInt32Trunc(0.0) == 0);
  CHECK(rex::ppc::FloatToInt32Trunc(-3.9) == -3);
  CHECK(rex::ppc::FloatToInt32Trunc(3.9) == 3);
  CHECK(rex::ppc::FloatToInt32Trunc(1e20) == INT_MAX);
  CHECK(rex::ppc::FloatToInt32Trunc(-1e20) == INT_MIN);
  CHECK(rex::ppc::FloatToInt32Trunc(inf) == INT_MAX);
  CHECK(rex::ppc::FloatToInt32Trunc(-inf) == INT_MIN);
  CHECK(rex::ppc::FloatToInt32Trunc(qnan) == static_cast<i64>(INT_MIN));

  CHECK(rex::ppc::FloatToInt32(-0.5) == -1);
  CHECK(rex::ppc::FloatToInt32(0.5) == 1);
  CHECK(rex::ppc::FloatToInt32(1e20) == INT_MAX);
  CHECK(rex::ppc::FloatToInt32(-1e20) == INT_MIN);
  CHECK(rex::ppc::FloatToInt32(qnan) == static_cast<i64>(INT_MIN));

  CHECK(rex::ppc::FloatToInt64Trunc(-3.9) == -3);
  CHECK(rex::ppc::FloatToInt64Trunc(0x1p63) == LLONG_MAX);
  CHECK(rex::ppc::FloatToInt64Trunc(-0x1p63) == LLONG_MIN);
  CHECK(rex::ppc::FloatToInt64Trunc(qnan) == static_cast<i64>(0x8000000000000000ULL));

  CHECK(rex::ppc::FloatToInt64(-0.5) == -1);
  CHECK(rex::ppc::FloatToInt64(0.5) == 1);
  CHECK(rex::ppc::FloatToInt64(0x1p63) == LLONG_MAX);
  CHECK(rex::ppc::FloatToInt64(qnan) == static_cast<i64>(0x8000000000000000ULL));

  rex::ppc::CRRegister cr{};
  cr.Compare(1.0, 2.0);
  CHECK((cr.lt == 1 && cr.gt == 0 && cr.eq == 0 && cr.un == 0));
  cr.Compare(2.0, 1.0);
  CHECK((cr.lt == 0 && cr.gt == 1 && cr.eq == 0 && cr.un == 0));
  cr.Compare(-0.0, 0.0);
  CHECK((cr.lt == 0 && cr.gt == 0 && cr.eq == 1 && cr.un == 0));
  cr.Compare(qnan, 1.0);
  CHECK((cr.lt == 0 && cr.gt == 0 && cr.eq == 0 && cr.un == 1));
  cr.Compare(1.0, qnan);
  CHECK((cr.lt == 0 && cr.gt == 0 && cr.eq == 0 && cr.un == 1));
  cr.Compare(qnan, qnan);
  CHECK((cr.lt == 0 && cr.gt == 0 && cr.eq == 0 && cr.un == 1));

  // Verify codegen emits the compact helpers for fctid/fctidz/fctiw/fctiwz/fsel.
  constexpr u32 kFctid = 0xFC20165C;   // fctid f1, f2
  constexpr u32 kFctidz = 0xFC20165E;  // fctidz f1, f2
  constexpr u32 kFctiw = 0xFC20101C;   // fctiw f1, f2
  constexpr u32 kFctiwz = 0xFC20101E;  // fctiwz f1, f2
  constexpr u32 kFsel = 0xFC2220EE;    // fsel f1, f2, f3, f4
  const std::string code =
      EmitFunction("compact_fp", {kFctid, kFctidz, kFctiw, kFctiwz, kFsel, kBlr}, true);
  CHECK(Count(code, "rex::ppc::FloatToInt64(") == 1);
  CHECK(Count(code, "rex::ppc::FloatToInt64Trunc(") == 1);
  CHECK(Count(code, "rex::ppc::FloatToInt32(") == 1);
  CHECK(Count(code, "rex::ppc::FloatToInt32Trunc(") == 1);
  CHECK(Count(code, "std::isgreaterequal(") == 1);
}

REX_TEST_CASE("VMX compact NEON helpers match PPC bit-for-bit on edge inputs",
              "[codegen][fpu][ppc]") {
  // ConvertSaturate<u32, f32> (vctuxs): NaN->0, neg->0, >=2^32->UINT_MAX, normal->trunc.
  alignas(16) const float f_in[4] = {
      std::numeric_limits<float>::quiet_NaN(), -5.5f, 4294967296.0f, 3000000000.0f};
  alignas(16) u32 u_out[4]{};
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(u_out),
                       rex::ppc::simd::ConvertSaturate<u32, f32>(simde_mm_load_ps(f_in)));
  CHECK(u_out[0] == 0u);
  CHECK(u_out[1] == 0u);
  CHECK(u_out[2] == 0xFFFFFFFFu);
  CHECK(u_out[3] == 3000000000u);

  // ConvertSaturate<i32, f32> (vctsxs): NaN->0, overflow->INT_MAX/INT_MIN, normal->trunc.
  alignas(16) const float s_in[4] = {
      std::numeric_limits<float>::quiet_NaN(), -1e20f, 1e20f, -42.75f};
  alignas(16) i32 s_out[4]{};
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(s_out),
                       rex::ppc::simd::ConvertSaturate<i32, f32>(simde_mm_load_ps(s_in)));
  CHECK(s_out[0] == 0);
  CHECK(s_out[1] == INT_MIN);
  CHECK(s_out[2] == INT_MAX);
  CHECK(s_out[3] == -42);

  // Convert<f32, u32> (vcfux): high-bit unsigned integers > INT_MAX.
  alignas(16) const u32 u2f_in[4] = {0u, 1u, 0x80000000u, 0xFFFFFF00u};
  alignas(16) float u2f_out[4]{};
  simde_mm_store_ps(u2f_out, rex::ppc::simd::Convert<f32, u32>(
                                 simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(u2f_in))));
  CHECK(u2f_out[0] == 0.0f);
  CHECK(u2f_out[1] == 1.0f);
  CHECK(u2f_out[2] == 2147483648.0f);
  CHECK(u2f_out[3] == 4294967040.0f);

  // PermuteBytes (vperm): verify indices 0..15 read a[15-i], 16..31 read b[15-(i-16)], high bits ignored.
  alignas(16) u8 a[16], b[16], c[16], p[16];
  for (u8 i = 0; i < 16; ++i) {
    a[i] = static_cast<u8>(0x10 + i);
    b[i] = static_cast<u8>(0x80 + i);
    c[i] = static_cast<u8>(0xE0 | ((i * 3) & 0x1F));
  }
  simde_mm_store_si128(
      reinterpret_cast<simde__m128i*>(p),
      rex::ppc::simd::PermuteBytes(simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(a)),
                                   simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(b)),
                                   simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(c))));
  for (u8 i = 0; i < 16; ++i) {
    const u8 sel = c[i] & 0x1F;
    const u8 expected = (sel < 16) ? a[15 - sel] : b[15 - (sel - 16)];
    CHECK(p[i] == expected);
  }

  // ShiftRightLanes<u16> with shift=16 (used by vrlh when sh==0).
  alignas(16) const u16 sh_a[8] = {0xFFFF, 0x8001, 0x1234, 0x00FF, 0xAAAA, 0x5555, 0x0001, 0x7FFF};
  alignas(16) const u16 sh_c[8] = {16, 1, 4, 8, 15, 0, 16, 12};
  alignas(16) u16 sh_out[8]{};
  simde_mm_store_si128(
      reinterpret_cast<simde__m128i*>(sh_out),
      rex::ppc::simd::ShiftRightLanes<u16>(
          simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(sh_a)),
          simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(sh_c))));
  for (int i = 0; i < 8; ++i) {
    const u16 expected = (sh_c[i] >= 16) ? u16{0} : static_cast<u16>(sh_a[i] >> sh_c[i]);
    CHECK(sh_out[i] == expected);
  }
}
