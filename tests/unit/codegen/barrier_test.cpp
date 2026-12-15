/**
 * @file        tests/unit/codegen/barrier_test.cpp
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
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "codegen/codegen_context.h"
#include "codegen/codegen_writer.h"
#include "codegen/module_stub.h"
#include <rex/ppc/vmx.h>

namespace fs = std::filesystem;
using namespace rex::codegen;

namespace {

using rex::test::Encode;

constexpr u32 kBase = 0x82000000;
constexpr u32 kSync = 0x7C0004AC;
constexpr u32 kLwsync = 0x7C2004AC;
constexpr u32 kEieio = 0x7C0006AC;
constexpr u32 kBlr = 0x4E800020;

std::string EmitFunction(std::string_view name, u32 barrier) {
  const rex::test::TempFolder folder(std::string("rexglue_barrier_") + std::string(name) + "_");
  const fs::path& root = folder.path;
  const std::vector<u8> data = Encode({barrier, kBlr});
  StubModule module;
  module.Load(kBase, data.data(), data.size());

  RecompilerConfig config;
  config.project_name = "testproj";
  config.out_directory_path = "generated";
  CodegenContext ctx = CodegenContext::Create(BinaryView::FromModule(module), std::move(config));
  ctx.SetConfigDir(root);
  ctx.GetAnalysisState().format = "xex";
  ctx.GetAnalysisState().load_address = kBase;
  ctx.GetAnalysisState().entry_point = kBase;
  ctx.GetAnalysisState().image_size = static_cast<u32>(data.size());
  auto* node = ctx.graph.AddFunction(kBase, 8, FunctionAuthority::kDiscovered, true);
  REQUIRE(node != nullptr);
  node->Discover({{kBase, 8}}, {}, {});
  node->Seal();

  CodegenWriter writer(ctx);
  REQUIRE(writer.Write(false));
  std::ifstream in(root / "generated" / "testproj_recomp.0.cpp", std::ios::binary);
  std::string code{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  rex::test::RemoveTree(root);
  return code;
}

bool Contains(const std::string& text, std::string_view needle) {
  return text.find(needle) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("sync emits a sequentially consistent fence", "[codegen][barrier]") {
  CHECK(Contains(EmitFunction("sync", kSync),
                 "std::atomic_thread_fence(std::memory_order_seq_cst);"));
}

REX_TEST_CASE("lwsync emits an acquire release fence", "[codegen][barrier]") {
  CHECK(Contains(EmitFunction("lwsync", kLwsync),
                 "std::atomic_thread_fence(std::memory_order_acq_rel);"));
}

REX_TEST_CASE("eieio emits a sequentially consistent fence", "[codegen][barrier]") {
  CHECK(Contains(EmitFunction("eieio", kEieio),
                 "std::atomic_thread_fence(std::memory_order_seq_cst);"));
}

namespace {

struct EmittedPair {
  std::string pch;
  std::string cpp;
};

EmittedPair EmitSequence(std::string_view name, std::initializer_list<u32> words,
                         bool non_volatile = true, u32 hook_offset = UINT32_MAX,
                         u32 helper_offset = UINT32_MAX) {
  const rex::test::TempFolder folder(std::string("rexglue_spin_") + std::string(name) + "_");
  const fs::path& root = folder.path;
  const std::vector<u8> data = Encode(words);
  const std::vector<u32> word_vec(words);
  const u32 total_size = static_cast<u32>(data.size());
  StubModule module;
  module.Load(kBase, data.data(), data.size());

  RecompilerConfig config;
  config.project_name = "testproj";
  config.out_directory_path = "generated";
  config.non_volatile_memory = non_volatile;
  if (hook_offset != UINT32_MAX) {
    MidAsmHook hook;
    hook.name = "rex_guest_poll";
    hook.after_instruction = true;
    config.mid_asm_hooks.emplace(kBase + hook_offset, std::move(hook));
  }

  CodegenContext ctx = CodegenContext::Create(BinaryView::FromModule(module), std::move(config));
  ctx.SetConfigDir(root);
  ctx.GetAnalysisState().format = "xex";
  ctx.GetAnalysisState().load_address = kBase;
  ctx.GetAnalysisState().entry_point = kBase;
  ctx.GetAnalysisState().image_size = total_size;

  const u32 main_size = helper_offset != UINT32_MAX ? helper_offset : total_size;
  auto* main_fn = ctx.graph.AddFunction(kBase, main_size, FunctionAuthority::kDiscovered, true);
  REQUIRE(main_fn != nullptr);
  main_fn->Discover({{kBase, main_size}}, {}, {});

  if (helper_offset != UINT32_MAX) {
    const u32 helper_addr = kBase + helper_offset;
    const u32 helper_size = total_size - helper_offset;
    auto* helper_fn =
        ctx.graph.AddFunction(helper_addr, helper_size, FunctionAuthority::kDiscovered, true);
    REQUIRE(helper_fn != nullptr);
    helper_fn->Discover({{helper_addr, helper_size}}, {}, {});
    helper_fn->Seal();
    for (u32 off = 0; off < main_size; off += 4) {
      const u32 w = word_vec[off / 4];
      if ((w >> 26) == 18 && (w & 1)) {
        ctx.graph.AddCallToFunction(kBase, kBase + off, CallTarget::MakeFunction(helper_fn));
      }
    }
  }
  main_fn->Seal();

  CodegenWriter writer(ctx);
  REQUIRE(writer.Write(false));
  auto read_file = [&](const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  };
  EmittedPair out{read_file(root / "generated" / "testproj_pch.h"),
                  read_file(root / "generated" / "testproj_recomp.0.cpp")};
  rex::test::RemoveTree(root);
  return out;
}

constexpr u32 kLwzR3R4 = 0x80640000;      // lwz r3, 0(r4)
constexpr u32 kCmpwiR3Zero = 0x2C030000;  // cmpwi r3, 0
constexpr u32 kBeqBack8 = 0x4182FFF8;     // beq -8
constexpr u32 kBeqBack12 = 0x4182FFF4;    // beq -12
constexpr u32 kBeqBack16 = 0x4182FFF0;    // beq -16
constexpr u32 kBneBack8 = 0x4082FFF8;     // bne -8
constexpr u32 kLisR4_8200 = 0x3C808200;   // lis r4, 0x8200
constexpr u32 kLdR7R4 = 0xE8E40000;       // ld r7, 0(r4)
constexpr u32 kAddiR4_8 = 0x38840008;     // addi r4, r4, 8
constexpr u32 kStdR7R3 = 0xF8E30000;      // std r7, 0(r3)
constexpr u32 kAddiR3_8 = 0x38630008;     // addi r3, r3, 8
constexpr u32 kBdnzBack16 = 0x4200FFF0;   // bdnz -16
constexpr u32 kStwR0R3 = 0x90030000;      // stw r0, 0(r3)
constexpr u32 kAddiR3_4 = 0x38630004;     // addi r3, r3, 4
constexpr u32 kBdnzBack8 = 0x4200FFF8;    // bdnz -8
constexpr u32 kLbzuR3_1R4 = 0x8C640001;   // lbzu r3, 1(r4)

// Simulates a recompiled guest spin-wait function under Release optimization with
// non-volatile memcpy loads and REX_SPIN_BARRIER() (std::atomic_signal_fence(acq_rel)).
[[gnu::noinline]] void SimulatedSpinWait(PPCContext& REX_RESTRICT ctx, u8* base) {
  const u32 addr = ctx.r4.u32;
  u32 val = 0;
loc_spin:
  std::atomic_signal_fence(std::memory_order_acq_rel);
  std::memcpy(&val, base + addr, sizeof(val));
  val = __builtin_bswap32(val);
  if (val == 0)
    goto loc_spin;
  ctx.r3.u64 = val;
}

}  // namespace

REX_TEST_CASE("Tight spin-wait loop emits REX_SPIN_BARRIER under non_volatile_memory",
              "[codegen][barrier][non-volatile]") {
  const auto out = EmitSequence("tight_spin", {kLwzR3R4, kCmpwiR3Zero, kBeqBack8, kBlr});
  CHECK(Contains(out.pch, "#define REX_CONFIG_NON_VOLATILE_MEMORY"));
  CHECK(Contains(out.cpp, "REX_SPIN_BARRIER();"));

  const auto opt_out = EmitSequence("tight_spin_off", {kLwzR3R4, kCmpwiR3Zero, kBeqBack8, kBlr},
                                    /*non_volatile=*/false);
  CHECK_FALSE(Contains(opt_out.pch, "#define REX_CONFIG_NON_VOLATILE_MEMORY"));
  CHECK_FALSE(Contains(opt_out.cpp, "REX_SPIN_BARRIER();"));
}

REX_TEST_CASE("Global-address spin loop emits REX_SPIN_BARRIER",
              "[codegen][barrier][non-volatile]") {
  const auto out =
      EmitSequence("global_spin", {kLisR4_8200, kLwzR3R4, kCmpwiR3Zero, kBeqBack12, kBlr});
  CHECK(Contains(out.cpp, "REX_SPIN_BARRIER();"));
}

REX_TEST_CASE("Spin loop with cold call off fast path still emits REX_SPIN_BARRIER",
              "[codegen][barrier][non-volatile]") {
  // loc_0: lwz r3,0(r4); cmpwi r3,0; beq +8 (skip); bl helper; skip: beq loc_0; blr; helper: blr
  constexpr u32 kBeqSkip8 = 0x41820008;
  constexpr u32 kBlHelper = 0x48000011;  // +16 bytes from offset 12 -> offset 28 (word 7)
  const auto out = EmitSequence("cold_call_spin",
                                {kLwzR3R4, kCmpwiR3Zero, kBeqSkip8, kBlHelper, kBeqBack16, kBlr,
                                 0x60000000, kBlr},
                                /*non_volatile=*/true, UINT32_MAX, /*helper_offset=*/28);
  CHECK(Contains(out.cpp, "REX_SPIN_BARRIER();"));
}

REX_TEST_CASE("Loop with barrier or midasm hook on every cycle skips redundant REX_SPIN_BARRIER",
              "[codegen][barrier][non-volatile]") {
  const auto with_lwsync =
      EmitSequence("lwsync_spin", {kLwzR3R4, kLwsync, kCmpwiR3Zero, kBeqBack12, kBlr});
  CHECK_FALSE(Contains(with_lwsync.cpp, "REX_SPIN_BARRIER();"));

  const auto with_hook = EmitSequence("hook_spin", {kLwzR3R4, kCmpwiR3Zero, kBeqBack8, kBlr},
                                      /*non_volatile=*/true, /*hook_offset=*/4);
  CHECK_FALSE(Contains(with_hook.cpp, "REX_SPIN_BARRIER();"));
}

REX_TEST_CASE("Counted memcpy, memset, and streaming strlen loops skip REX_SPIN_BARRIER",
              "[codegen][barrier][non-volatile]") {
  const auto memcpy_out = EmitSequence(
      "memcpy_bdnz", {kLdR7R4, kAddiR4_8, kStdR7R3, kAddiR3_8, kBdnzBack16, kBlr});
  CHECK_FALSE(Contains(memcpy_out.cpp, "REX_SPIN_BARRIER();"));

  const auto memset_out =
      EmitSequence("memset_bdnz", {kStwR0R3, kAddiR3_4, kBdnzBack8, kBlr});
  CHECK_FALSE(Contains(memset_out.cpp, "REX_SPIN_BARRIER();"));

  const auto strlen_out =
      EmitSequence("strlen_lbzu", {kLbzuR3_1R4, kCmpwiR3Zero, kBneBack8, kBlr});
  CHECK_FALSE(Contains(strlen_out.cpp, "REX_SPIN_BARRIER();"));
}

REX_TEST_CASE("Non-volatile spin loop with signal fence observes cross-thread store",
              "[codegen][barrier][non-volatile]") {
  alignas(16) std::array<u8, 64> guest_ram{};
  PPCContext ctx{};
  ctx.r4.u32 = 16;

  std::atomic<bool> done{false};
  std::thread writer([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const u32 be_val = __builtin_bswap32(0x12345678u);
    reinterpret_cast<std::atomic<u32>*>(guest_ram.data() + 16)
        ->store(be_val, std::memory_order_release);
  });

  SimulatedSpinWait(ctx, guest_ram.data());
  done.store(true, std::memory_order_release);
  writer.join();

  CHECK(done.load());
  CHECK(ctx.r3.u32 == 0x12345678u);
}

REX_TEST_CASE("ToGuestByteOrder reverses all 16 vector lanes bit-identically",
              "[codegen][ppc][simd]") {
  alignas(16) std::array<u8, 16> input{};
  for (u8 i = 0; i < 16; ++i) {
    input[i] = static_cast<u8>(0x10u + i);
  }
  const simde__m128i reversed = rex::ppc::simd::ToGuestByteOrder(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(input.data())));
  alignas(16) std::array<u8, 16> output{};
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(output.data()), reversed);
  for (u8 i = 0; i < 16; ++i) {
    CHECK(output[i] == input[15u - i]);
  }
}
