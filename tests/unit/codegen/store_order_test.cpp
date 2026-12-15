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
constexpr std::string_view kAcquireFence = "std::atomic_thread_fence(std::memory_order_acquire);";

constexpr u32 Stw(u32 rs, u32 ra, u32 d) { return (36u << 26) | (rs << 21) | (ra << 16) | (d & 0xFFFF); }
constexpr u32 StoreX(u32 xo, u32 rs, u32 ra, u32 rb) {
  return (31u << 26) | (rs << 21) | (ra << 16) | (rb << 11) | (xo << 1);
}
constexpr u32 Stwx(u32 rs, u32 ra, u32 rb) { return StoreX(151, rs, ra, rb); }
constexpr u32 Stbx(u32 rs, u32 ra, u32 rb) { return StoreX(215, rs, ra, rb); }
constexpr u32 kSkipOne = 0x48000008;  // b +8
constexpr u32 Lwz(u32 rd, u32 ra, u32 d) { return (32u << 26) | (rd << 21) | (ra << 16) | (d & 0xFFFF); }
constexpr u32 Lwzu(u32 rd, u32 ra, u32 d) { return (33u << 26) | (rd << 21) | (ra << 16) | (d & 0xFFFF); }
constexpr u32 Addi(u32 rd, u32 ra, u32 imm) { return (14u << 26) | (rd << 21) | (ra << 16) | (imm & 0xFFFF); }
constexpr u32 Cmpw(u32 cr, u32 ra, u32 rb) { return (31u << 26) | (cr << 23) | (ra << 16) | (rb << 11); }
constexpr u32 Cmplw(u32 cr, u32 ra, u32 rb) {
  return (31u << 26) | (cr << 23) | (ra << 16) | (rb << 11) | (32u << 1);
}
constexpr u32 Cmpwi(u32 cr, u32 ra, u32 imm) {
  return (11u << 26) | (cr << 23) | (ra << 16) | (imm & 0xFFFF);
}
constexpr u32 Subf(u32 rd, u32 ra, u32 rb, bool rc = false) {
  return (31u << 26) | (rd << 21) | (ra << 16) | (rb << 11) | (40u << 1) | (rc ? 1u : 0u);
}
constexpr u32 Xor(u32 ra, u32 rs, u32 rb, bool rc = false) {
  return (31u << 26) | (rs << 21) | (ra << 16) | (rb << 11) | (316u << 1) | (rc ? 1u : 0u);
}
constexpr u32 Bc(u32 bo, u32 bi, i32 bd) {
  return (16u << 26) | (bo << 21) | (bi << 16) | (static_cast<u32>(bd) & 0xFFFCu);
}
constexpr u32 Beq(u32 cr, i32 bd) { return Bc(12, cr * 4 + 2, bd); }
constexpr u32 Bne(u32 cr, i32 bd) { return Bc(4, cr * 4 + 2, bd); }
constexpr u32 Bge(u32 cr, i32 bd) { return Bc(4, cr * 4 + 0, bd); }
constexpr u32 Beqlr(u32 cr) { return (19u << 26) | (12u << 21) | ((cr * 4 + 2) << 16) | (16u << 1); }
constexpr u32 BRel(i32 li) { return (18u << 26) | (static_cast<u32>(li) & 0x03FFFFFCu); }

std::string Emit(std::string_view name, std::initializer_list<u32> words, bool fences = true,
                 bool counter_fences = true, bool acquire_fences = true) {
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
  config.load_order_acquire_fences = acquire_fences;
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

size_t CountOccurrences(const std::string& code, std::string_view needle) {
  size_t n = 0;
  for (size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + 1)) {
    ++n;
  }
  return n;
}

size_t Fences(const std::string& code) {
  return CountOccurrences(code, kFence);
}

size_t AcquireFences(const std::string& code) {
  return CountOccurrences(code, kAcquireFence);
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

// Consumer ring drain (read_ptr vs write_ptr, write_count vs read_count -> payload load).
REX_TEST_CASE("consumer dual-word ring check emits an acquire fence before payload load",
              "[codegen][store-order][acquire-fence]") {
  const std::string code = Emit("ring_consume", {
      Lwz(30, 31, 24),          // read_ptr = ring->read_ptr
      Lwz(11, 31, 20),          // write_ptr = ring->write_ptr
      Cmplw(6, 30, 11),         // cmplw cr6, r30, r11
      Bge(6, 28),               // bge cr6, exit (+28 -> blr)
      Lwz(7, 31, 0),            // write_count = ring->write_count
      Lwz(6, 31, 4),            // read_count = ring->read_count
      Subf(5, 6, 7, true),      // subf. r5, r6, r7
      Beq(0, 12),               // beq exit (+12 -> blr)
      Lwz(4, 30, 0),            // payload = read_ptr->callback
      Lwz(3, 30, 4),            // payload = read_ptr->size
      kBlr,
  });
  REQUIRE(AcquireFences(code) == 2);
  const size_t last_acquire = code.rfind(kAcquireFence);
  const size_t write_count_load = code.find("ctx.r31.u32 + 0)");
  const size_t payload_load = code.find("ctx.r30.u32 + 0)");
  REQUIRE(write_count_load != std::string::npos);
  REQUIRE(payload_load != std::string::npos);
  CHECK(write_count_load < last_acquire);
  CHECK(last_acquire < payload_load);
}

REX_TEST_CASE("consumer acquire fence covers taken branch, conditional return, and xor diff",
              "[codegen][store-order][acquire-fence]") {
  // Taken consumer branch: bne loc_consume; blr; loc_consume: lwz r4, 0(r30); blr
  const std::string taken = Emit("taken_consume", {
      Lwz(7, 31, 0),
      Lwz(6, 31, 4),
      Cmpw(6, 7, 6),
      Bne(6, 8),
      kBlr,
      Lwz(4, 30, 0),
      kBlr,
  });
  REQUIRE(AcquireFences(taken) == 1);
  CHECK(taken.find(kAcquireFence) < taken.find("if (!cr6.eq) goto"));

  // Non-record subf + cmpwi 0 + beqlr: fence goes after early return, before payload load.
  const std::string early_ret = Emit("subf_beqlr", {
      Lwz(7, 31, 0),
      Lwz(6, 31, 4),
      Subf(5, 6, 7, false),
      Cmpwi(6, 5, 0),
      Beqlr(6),
      Lwz(4, 30, 0),
      kBlr,
  });
  REQUIRE(AcquireFences(early_ret) == 1);
  const size_t ret_pos = early_ret.find("if (cr6.eq) return;");
  const size_t fence_pos = early_ret.find(kAcquireFence);
  const size_t payload_pos = early_ret.find("ctx.r30.u32 + 0)");
  CHECK(ret_pos < fence_pos);
  CHECK(fence_pos < payload_pos);

  // xor. comparing two words from the same object.
  const std::string xor_cmp = Emit("xor_consume", {
      Lwz(7, 31, 0),
      Lwz(6, 31, 4),
      Xor(5, 7, 6, true),
      Beq(0, 8),
      Lwz(4, 30, 0),
      kBlr,
  });
  CHECK(AcquireFences(xor_cmp) == 1);
}

REX_TEST_CASE("pure spin-wait loop emits a single acquire fence on exit, not inside the loop",
              "[codegen][store-order][acquire-fence]") {
  // Bottom-tested single-flag spin loop: loc: lwz r3, 0(r4); cmpwi r3, 0; beq loc; lwz r5, 4(r4); blr
  const std::string bottom = Emit("spin_bottom", {
      Lwz(3, 4, 0),
      Cmpwi(0, 3, 0),
      Beq(0, -8),
      Lwz(5, 4, 4),
      kBlr,
  });
  REQUIRE(AcquireFences(bottom) == 1);
  const size_t branch_pos = bottom.find("if (cr0.eq) goto loc_");
  const size_t fence_pos = bottom.find(kAcquireFence);
  const size_t payload_pos = bottom.find("ctx.r4.u32 + 4)");
  CHECK(branch_pos < fence_pos);
  CHECK(fence_pos < payload_pos);

  // Top-tested spin loop: loc: lwz r3, 0(r4); cmpwi r3, 0; bne done; b loc; done: lwz r5, 4(r4); blr
  const std::string top = Emit("spin_top", {
      Lwz(3, 4, 0),
      Cmpwi(0, 3, 0),
      Bne(0, 8),
      BRel(-12),
      Lwz(5, 4, 4),
      kBlr,
  });
  REQUIRE(AcquireFences(top) == 1);
  const size_t done_label = top.find("loc_82000010:");
  const size_t top_fence = top.find(kAcquireFence);
  const size_t top_payload = top.find("ctx.r4.u32 + 4)");
  REQUIRE(done_label != std::string::npos);
  CHECK(done_label < top_fence);
  CHECK(top_fence < top_payload);
}

REX_TEST_CASE("non-ring checks and non-spin loops do not emit acquire fences",
              "[codegen][store-order][acquire-fence]") {
  // Single-word null/flag check.
  CHECK(AcquireFences(Emit("single_flag", {Lwz(3, 31, 0), Cmpwi(0, 3, 0), Beq(0, 8),
                                           Lwz(4, 31, 4), kBlr})) == 0);
  // Stack-slot comparison.
  CHECK(AcquireFences(Emit("stack_pair", {Lwz(3, 1, 8), Lwz(4, 1, 12), Cmpw(0, 3, 4),
                                          Beq(0, 8), Lwz(5, 30, 0), kBlr})) == 0);
  // Same offset compared with itself.
  CHECK(AcquireFences(Emit("same_disp", {Lwz(3, 31, 0), Lwz(4, 31, 0), Cmpw(0, 3, 4),
                                         Beq(0, 8), Lwz(5, 30, 0), kBlr})) == 0);
  // Different base registers.
  CHECK(AcquireFences(Emit("diff_base", {Lwz(3, 30, 0), Lwz(4, 31, 4), Cmpw(0, 3, 4),
                                         Beq(0, 8), Lwz(5, 30, 8), kBlr})) == 0);
  // Base register modified between loads.
  CHECK(AcquireFences(Emit("base_moved_acq", {Lwz(3, 31, 0), Addi(31, 31, 4), Lwz(4, 31, 4),
                                              Cmpw(0, 3, 4), Beq(0, 8), Lwz(5, 30, 0), kBlr})) == 0);
  // Explicit lwsync already present.
  CHECK(AcquireFences(Emit("has_lwsync", {Lwz(3, 31, 0), Lwz(4, 31, 4), kLwsync, Cmpw(0, 3, 4),
                                          Beq(0, 8), Lwz(5, 30, 0), kBlr})) == 0);
  // Linked-list walk (pointer chased in loop).
  CHECK(AcquireFences(Emit("linked_list", {Lwz(3, 3, 0), Cmpwi(0, 3, 0), Bne(0, -8), kBlr})) == 0);
  // Streaming array scan (update load).
  CHECK(AcquireFences(Emit("stream_lwzu", {Lwzu(3, 4, 4), Cmpwi(0, 3, 0), Bne(0, -8), kBlr})) == 0);
  // Loop containing a store.
  CHECK(AcquireFences(Emit("store_loop", {Lwz(3, 4, 0), Stw(5, 4, 4), Cmpwi(0, 3, 0),
                                          Beq(0, -12), kBlr})) == 0);
}

REX_TEST_CASE("load_order_acquire_fences = false emits no acquire fences",
              "[codegen][store-order][acquire-fence]") {
  CHECK(AcquireFences(Emit("acq_off_ring",
                           {Lwz(7, 31, 0), Lwz(6, 31, 4), Subf(5, 6, 7, true), Beq(0, 8),
                            Lwz(4, 30, 0), kBlr},
                           true, true, false)) == 0);
  CHECK(AcquireFences(Emit("acq_off_spin", {Lwz(3, 4, 0), Cmpwi(0, 3, 0), Beq(0, -8),
                                            Lwz(5, 4, 4), kBlr},
                           true, true, false)) == 0);
}
