// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/codegen/store_order_test.cpp
 *
 * @brief       Release fences next to lwsync/sync/eieio (RecompilerConfig::store_order_fences) and
 *              before counter publishes (RecompilerConfig::store_order_counter_fences).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"
#include "ppc_words.h"

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "codegen/codegen_context.h"
#include "codegen/codegen_writer.h"
#include "codegen/module_stub.h"

namespace fs = std::filesystem;
using namespace rex::codegen;

namespace {

using rex::test::Encode;

constexpr u32 kBase = 0x82000000;
constexpr u32 kLwsync = 0x7C2004AC;
constexpr u32 kBlr = 0x4E800020;
constexpr std::string_view kFence = "std::atomic_thread_fence(std::memory_order_release);";

constexpr u32 Stw(u32 rs, u32 ra, u32 d) { return (36u << 26) | (rs << 21) | (ra << 16) | (d & 0xFFFF); }
constexpr u32 StoreX(u32 xo, u32 rs, u32 ra, u32 rb) {
  return (31u << 26) | (rs << 21) | (ra << 16) | (rb << 11) | (xo << 1);
}
constexpr u32 Stwx(u32 rs, u32 ra, u32 rb) { return StoreX(151, rs, ra, rb); }
constexpr u32 Stbx(u32 rs, u32 ra, u32 rb) { return StoreX(215, rs, ra, rb); }
constexpr u32 kSkipOne = 0x48000008;  // b +8
constexpr u32 Lwz(u32 rd, u32 ra, u32 d) { return (32u << 26) | (rd << 21) | (ra << 16) | (d & 0xFFFF); }
constexpr u32 Addi(u32 rd, u32 ra, u32 imm) { return (14u << 26) | (rd << 21) | (ra << 16) | (imm & 0xFFFF); }

std::string Emit(std::string_view name, std::initializer_list<u32> words, bool fences = true,
                 bool counter_fences = true) {
  const rex::test::TempFolder folder(std::string("rexglue_store_order_") + std::string(name) + "_");
  const fs::path& root = folder.path;
  const std::vector<u8> data = Encode(words);
  const u32 size = static_cast<u32>(data.size());
  StubModule module;
  module.Load(kBase, data.data(), data.size());

  RecompilerConfig config;
  config.project_name = "testproj";
  config.out_directory_path = "generated";
  config.store_order_fences = fences;
  config.store_order_counter_fences = counter_fences;
  CodegenContext ctx = CodegenContext::Create(BinaryView::FromModule(module), std::move(config));
  ctx.SetConfigDir(root);
  ctx.GetAnalysisState().format = "xex";
  ctx.GetAnalysisState().load_address = kBase;
  ctx.GetAnalysisState().entry_point = kBase;
  ctx.GetAnalysisState().image_size = size;
  auto* node = ctx.graph.AddFunction(kBase, size, FunctionAuthority::kDiscovered, true);
  REQUIRE(node != nullptr);
  node->Discover({{kBase, size}}, {}, {});
  node->Seal();

  CodegenWriter writer(ctx);
  REQUIRE(writer.Write(false));
  std::ifstream in(root / "generated" / "testproj_recomp.0.cpp", std::ios::binary);
  std::string code{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  rex::test::RemoveTree(root);
  return code;
}

size_t Fences(const std::string& code) {
  size_t n = 0;
  for (size_t at = code.find(kFence); at != std::string::npos; at = code.find(kFence, at + 1)) {
    ++n;
  }
  return n;
}

}  // namespace

// BO2's effects collector (0x822F4834): lwsync, first index, then the reader count that releases it.
REX_TEST_CASE("the second store after an lwsync is fenced from the first", "[codegen][store-order]") {
  const std::string code = Emit("collector", {kLwsync, Stw(31, 11, 24), Stw(23, 10, 2096), kBlr});
  REQUIRE(Fences(code) == 1);
  const size_t first = code.find("+ 24,");
  const size_t fence = code.find(kFence);
  const size_t second = code.find("+ 2096,");
  CHECK(first < fence);
  CHECK(fence < second);
}

// BO2's zone loader decompress job (0x822AD074): offset, then busy = 0, and only then the lwsync.
REX_TEST_CASE("the last store before a barrier is fenced from the earlier ones", "[codegen][store-order]") {
  const std::string code = Emit("decompress", {Stwx(21, 29, 9), Stbx(21, 29, 8), kLwsync, kBlr});
  REQUIRE(Fences(code) == 1);
  CHECK(code.find("REX_STORE_U32") < code.find(kFence));
  CHECK(code.find(kFence) < code.find("REX_STORE_U8"));
}

REX_TEST_CASE("stack stores next to a barrier are not fenced", "[codegen][store-order]") {
  CHECK(Fences(Emit("stack", {kLwsync, Stw(3, 1, 8), Stw(4, 1, 12), kBlr})) == 0);
  CHECK(Fences(Emit("stack_mix", {kLwsync, Stw(31, 11, 24), Stw(4, 1, 12), kBlr})) == 0);
}

REX_TEST_CASE("stores with no barrier, or past a branch, are not fenced", "[codegen][store-order]") {
  CHECK(Fences(Emit("plain", {Stw(31, 11, 24), Stw(23, 10, 2096), kBlr})) == 0);
  CHECK(Fences(Emit("branch", {kLwsync, Stw(31, 11, 24), kSkipOne, 0x60000000, Stw(23, 10, 2096), kBlr})) == 0);
}

REX_TEST_CASE("store_order_fences = false emits no fences", "[codegen][store-order]") {
  CHECK(Fences(Emit("off", {kLwsync, Stw(31, 11, 24), Stw(23, 10, 2096), kBlr}, false)) == 0);
  CHECK(Fences(Emit("off_before", {Stwx(21, 29, 9), Stbx(21, 29, 8), kLwsync, kBlr}, false)) == 0);
}

// NFSMW's deferred-job ring append (sub_823C8210): callback, size, write end, then count = count + 1.
REX_TEST_CASE("a counter publish is fenced from the stores before it", "[codegen][store-order]") {
  const std::string code = Emit("ring", {Stw(28, 30, 0), Stw(29, 30, 4), Stw(11, 31, 20), Lwz(11, 31, 0),
                                         Addi(6, 11, 1), Stw(6, 31, 0), kBlr});
  REQUIRE(Fences(code) == 1);
  const size_t fence = code.find(kFence);
  CHECK(code.find("+ 20,") < fence);
  CHECK(code.rfind("REX_STORE_U32") > fence);
  CHECK(Fences(Emit("in_place", {Stw(3, 30, 8), Lwz(11, 31, 0), Addi(11, 11, 1), Stw(11, 31, 0), kBlr})) == 1);
  CHECK(Fences(Emit("down", {Stw(3, 30, 8), Lwz(11, 31, 16), Addi(11, 11, 0xFFFF), Stw(11, 31, 16), kBlr})) == 1);
}

REX_TEST_CASE("counter stores that publish nothing, or another word, are not fenced", "[codegen][store-order]") {
  CHECK(Fences(Emit("alone", {Lwz(11, 31, 0), Addi(11, 11, 1), Stw(11, 31, 0), kBlr})) == 0);
  CHECK(Fences(Emit("stack_before", {Stw(3, 1, 8), Lwz(11, 31, 0), Addi(11, 11, 1), Stw(11, 31, 0), kBlr})) == 0);
  CHECK(Fences(Emit("other_word", {Stw(3, 30, 8), Lwz(11, 31, 0), Addi(11, 11, 1), Stw(11, 31, 4), kBlr})) == 0);
  CHECK(Fences(Emit("base_moved", {Stw(3, 30, 8), Lwz(11, 31, 0), Addi(31, 31, 4), Addi(11, 11, 1),
                                   Stw(11, 31, 0), kBlr})) == 0);
  CHECK(Fences(Emit("value_replaced", {Stw(3, 30, 8), Lwz(11, 31, 0), Addi(11, 11, 1), Lwz(11, 30, 0),
                                       Stw(11, 31, 0), kBlr})) == 0);
  CHECK(Fences(Emit("branch", {Stw(3, 30, 8), Lwz(11, 31, 0), Addi(11, 11, 1), kSkipOne, 0x60000000,
                               Stw(11, 31, 0), kBlr})) == 0);
}

REX_TEST_CASE("a store both rules pick gets one fence", "[codegen][store-order]") {
  CHECK(Fences(Emit("both", {kLwsync, Stw(3, 30, 8), Lwz(11, 31, 0), Addi(11, 11, 1), Stw(11, 31, 0), kBlr})) == 1);
}

REX_TEST_CASE("store_order_counter_fences = false emits no counter fences", "[codegen][store-order]") {
  CHECK(Fences(Emit("counter_off", {Stw(3, 30, 8), Lwz(11, 31, 0), Addi(11, 11, 1), Stw(11, 31, 0), kBlr}, true,
                    false)) == 0);
}
