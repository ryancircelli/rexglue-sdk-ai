// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/codegen/conditional_branch_test.cpp
 * @brief       Conditional branches to the emitted function's own blocks
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "codegen/codegen_context.h"
#include "codegen/module_stub.h"
#include <rex/memory/endian.h>

using namespace rex::codegen;
using rex::u32;
using rex::u8;

namespace {

constexpr u32 kBase = 0x82000000;

// A function whose blocks are interleaved with an overlapping shadow node:
//
//   +0x00  blr                 block 1
//   +0x04  cmpwi cr6,r11,1     block 2
//   +0x08  bne cr6,+0x1C       to +0x24 (block 4)
//   +0x0C  cmpwi cr6,r11,0
//   +0x10  bne cr6,+0x0C       to +0x1C (block 3)
//   +0x14  li r3,1
//   +0x18  blr
//   +0x1C  li r3,2             block 3
//   +0x20  blr
//   +0x24  li r3,3             block 4
//   +0x28  blr
//
// The shadow node (base +0x04, block +0x04..+0x14) holds both branch sites but neither target, so
// the graph's by-base caller lookup finds the shadow node and classifies both targets as unknown,
// although they are blocks of the function being emitted.
const std::vector<u32> kOverlapped = {0x4E800020, 0x2F0B0001, 0x409A001C, 0x2F0B0000,
                                      0x409A000C, 0x38600001, 0x4E800020, 0x38600002,
                                      0x4E800020, 0x38600003, 0x4E800020};

struct Fixture {
  std::vector<u8> data;
  StubModule module;
  std::unique_ptr<CodegenContext> ctx;

  explicit Fixture(const std::vector<u32>& words) {
    for (u32 word : words) {
      data.resize(data.size() + 4);
      rex::memory::store<be_u32>(data.data() + data.size() - 4, word);
    }
    module.Load(kBase, data.data(), data.size());
    RecompilerConfig config;
    config.project_name = "branchtest";
    ctx = std::make_unique<CodegenContext>(
        CodegenContext::Create(BinaryView::FromModule(module), std::move(config)));
  }

  FunctionNode* Add(u32 base, u32 size, std::vector<Block> blocks) {
    FunctionNode* node = ctx->graph.AddFunction(base, size, FunctionAuthority::kDiscovered, true);
    REQUIRE(node != nullptr);
    node->Discover(std::move(blocks), {}, {});
    node->Seal();
    return node;
  }

  std::string Emit(const FunctionNode* node, u32 entry_point = 0) const {
    EmitContext emit{ctx->GetBinary(), ctx->GetConfig(), ctx->graph, ctx->GetLimits(), entry_point};
    return node->EmitCpp(emit);
  }
};

bool Has(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("A conditional branch binds to an own block shadowed by an overlapping node",
              "[codegen][branch]") {
  Fixture fx(kOverlapped);
  FunctionNode* outer = fx.Add(kBase, 0x2C,
                               {{kBase + 0x00, 0x04},
                                {kBase + 0x04, 0x14},
                                {kBase + 0x1C, 0x04},
                                {kBase + 0x24, 0x04}});
  fx.Add(kBase + 0x04, 0x10, {{kBase + 0x04, 0x10}});

  REQUIRE(fx.ctx->graph.ClassifyTarget(kBase + 0x24, kBase + 0x08, false) ==
          TargetType::kUnknown);

  const std::string code = fx.Emit(outer);
  INFO("emitted code:\n" << code);
  CHECK(Has(code, "goto loc_82000024"));
  CHECK(Has(code, "goto loc_8200001C"));
  CHECK_FALSE(Has(code, "FATAL"));
}

REX_TEST_CASE("A conditional branch within a function without overlapping nodes",
              "[codegen][branch]") {
  Fixture fx(kOverlapped);
  FunctionNode* node = fx.Add(kBase, 0x2C,
                              {{kBase + 0x00, 0x04},
                               {kBase + 0x04, 0x14},
                               {kBase + 0x1C, 0x04},
                               {kBase + 0x24, 0x04}});

  const std::string code = fx.Emit(node);
  INFO("emitted code:\n" << code);
  CHECK(Has(code, "goto loc_82000024"));
  CHECK(Has(code, "goto loc_8200001C"));
  CHECK_FALSE(Has(code, "FATAL"));
}

REX_TEST_CASE("A conditional branch to a target outside every block stays fatal",
              "[codegen][branch]") {
  // cmpwi cr6,r11,1; bne cr6,+0x100; blr
  Fixture fx({0x2F0B0001, 0x409A0100, 0x4E800020});
  FunctionNode* node = fx.Add(kBase, 0x0C, {{kBase, 0x0C}});

  const std::string code = fx.Emit(node);
  INFO("emitted code:\n" << code);
  CHECK(Has(code, "Unresolved branch from 0x82000004 to 0x82000104"));
}

REX_TEST_CASE("A linked branch to a callee inside an overlapping extent is a call",
              "[codegen][branch]") {
  Fixture fx({0x48000011, 0x4E800020, 0x60000000, 0x60000000, 0x4E800020});
  auto* outer = fx.Add(kBase, 20, {{kBase, 8}});
  auto* callee = fx.Add(kBase + 16, 4, {{kBase + 16, 4}});
  REQUIRE(callee != nullptr);
  fx.ctx->graph.AddUnresolvedJumpToFunction(kBase, kBase, kBase + 16, true, false);
  const auto code = fx.Emit(outer);
  CHECK(Has(code, "sub_82000010(ctx, base);"));
  CHECK_FALSE(Has(code, "goto loc_82000010"));
}

REX_TEST_CASE("A linked branch to next instruction only writes LR",
              "[codegen][branch]") {
  Fixture fx({0x48000005, 0x4E800020});
  const auto code = fx.Emit(fx.Add(kBase, 8, {{kBase, 8}}));
  CHECK(Has(code, "ctx.lr = 0x82000004;"));
  CHECK_FALSE(Has(code, "goto loc_"));
  CHECK_FALSE(Has(code, "FATAL"));
}

REX_TEST_CASE("Calls and tail branches to the entrypoint use its emitted xstart symbol",
              "[codegen][branch]") {
  for (u32 branch : {0x48000011u, 0x48000010u, 0x409A0010u}) {
    Fixture fx({branch, 0x4E800020, 0x60000000, 0x60000000, 0x4E800020});
    auto* outer = fx.Add(kBase, 4, {{kBase, 4}});
    fx.Add(kBase + 16, 4, {{kBase + 16, 4}});
    fx.ctx->graph.AddUnresolvedJumpToFunction(kBase, kBase, kBase + 16,
                                               branch == 0x48000011u, branch == 0x409A0010u);
    const auto code = fx.Emit(outer, kBase + 16);
    CHECK(Has(code, "xstart(ctx, base);"));
    CHECK_FALSE(Has(code, "sub_82000010(ctx, base);"));
  }
}

REX_TEST_CASE("Fallthrough from a gap stub into the entrypoint uses xstart",
              "[codegen][branch]") {
  Fixture fx({0x60000000, 0x60000000, 0x4E800020});
  auto* outer = fx.Add(kBase, 8, {{kBase, 8}});
  fx.Add(kBase + 8, 4, {{kBase + 8, 4}});
  const auto code = fx.Emit(outer, kBase + 8);
  CHECK(Has(code, "xstart(ctx, base);"));
  CHECK_FALSE(Has(code, "sub_82000008(ctx, base);"));
}
