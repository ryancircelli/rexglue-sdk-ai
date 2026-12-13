/**
 * @file        tests/unit/gpu/shader_translation_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/utility.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/shader.h"
#include "temp_folder.h"

namespace {

std::atomic<int> g_destroyed{0};

class CountedShader final : public rex::gpu::Shader {
 public:
  using Shader::Shader;

  class CountedTranslation final : public Translation {
   public:
    CountedTranslation(Shader& shader, rex::u64 modification) : Translation(shader, modification) {}
    ~CountedTranslation() override { ++g_destroyed; }
  };

  const std::vector<VertexBinding>& GetVertexBindings() const { return vertex_bindings_; }

 protected:
  std::unique_ptr<Translation> CreateTranslationInstance(rex::u64 modification) override {
    return std::make_unique<CountedTranslation>(*this, modification);
  }
};

constexpr std::array<rex::u32, 2> kUcode{0, 0};

void WriteControlFlow(std::vector<rex::u32>& ucode, rex::u32 index, rex::u32 low, rex::u32 high) {
  rex::u32* pair = ucode.data() + size_t{index >> 1} * 3;
  if (!(index & 1)) {
    pair[0] = low;
    pair[1] |= high & 0xFFFF;
  } else {
    pair[1] |= (low & 0xFFFF) << 16;
    pair[2] = (low >> 16) | ((high & 0xFFFF) << 16);
  }
}

void WriteExec(std::vector<rex::u32>& ucode, rex::u32 index, bool end, rex::u32 address,
               rex::u32 count, rex::u32 sequence) {
  using Opcode = rex::xenos::ucode::ControlFlowOpcode;
  const auto opcode = end ? Opcode::kExecEnd : Opcode::kExec;
  WriteControlFlow(ucode, index, address | (count << 12) | (sequence << 16),
                   (rex::u32{1} << 9) | (std::to_underlying(opcode) << 12));
}

/**
 * A vertex shader of 8 control flow instructions: alloc position, cond_exec b0 of a serialized ALU
 * instruction, cond_exec_pred, cond_call b1 to L6, cond_jmp b2 to L5, exec_end, exec and return.
 * Every exec runs the ALU add at address 4. Native endian.
 */
std::vector<rex::u32> ControlFlowProgram() {
  using rex::u32;
  using Opcode = rex::xenos::ucode::ControlFlowOpcode;
  constexpr u32 kAddress = 4;
  constexpr u32 kCondition = u32{1} << 10;
  const auto opcode = [](Opcode op) { return std::to_underlying(op) << 12; };
  std::vector<u32> ucode(size_t{kAddress + 1} * 3);
  WriteControlFlow(ucode, 0, 0, (u32{1} << 9) | opcode(Opcode::kAlloc));
  WriteControlFlow(ucode, 1, kAddress | (1 << 12) | (0b10 << 16),
                   kCondition | opcode(Opcode::kCondExec));
  WriteControlFlow(ucode, 2, kAddress | (1 << 12), kCondition | opcode(Opcode::kCondExecPred));
  WriteControlFlow(ucode, 3, 6, (1 << 2) | kCondition | opcode(Opcode::kCondCall));
  WriteControlFlow(ucode, 4, 5, (2 << 2) | kCondition | opcode(Opcode::kCondJmp));
  WriteExec(ucode, 5, true, kAddress, 1, 0);
  WriteExec(ucode, 6, false, kAddress, 1, 0);
  WriteControlFlow(ucode, 7, 0, opcode(Opcode::kReturn));
  // add r1.xyzw, r0, c2
  ucode[kAddress * 3] = 1u | (0b1111u << 16) |
                        (std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kRetainPrev) << 26);
  ucode[kAddress * 3 + 2] = 0u | (2u << 8) | (0u << 16) |
                            (std::to_underlying(rex::xenos::ucode::AluVectorOpcode::kAdd) << 24) |
                            (u32{1} << 29) | (u32{0} << 30) | (u32{1} << 31);
  return ucode;
}

void CheckSameAnalysis(const CountedShader& a, const CountedShader& b) {
  REQUIRE(a.IsUcodeAnalyzed());
  REQUIRE(b.IsUcodeAnalyzed());
  const auto& a_textures = a.GetTextureBindings();
  const auto& b_textures = b.GetTextureBindings();
  REQUIRE(a_textures.size() == b_textures.size());
  for (size_t i = 0; i < a_textures.size(); ++i) {
    CHECK(a_textures[i].fetch_constant == b_textures[i].fetch_constant);
    CHECK(a_textures[i].binding_index == b_textures[i].binding_index);
  }
  const auto& a_vertices = a.GetVertexBindings();
  const auto& b_vertices = b.GetVertexBindings();
  REQUIRE(a_vertices.size() == b_vertices.size());
  for (size_t i = 0; i < a_vertices.size(); ++i) {
    CHECK(a_vertices[i].fetch_constant == b_vertices[i].fetch_constant);
    CHECK(a_vertices[i].stride_words == b_vertices[i].stride_words);
    CHECK(a_vertices[i].attributes.size() == b_vertices[i].attributes.size());
  }
  const auto& a_map = a.GetConstantRegisterMap();
  const auto& b_map = b.GetConstantRegisterMap();
  CHECK(std::ranges::equal(a_map.float_bitmap, b_map.float_bitmap));
  CHECK(a_map.loop_bitmap == b_map.loop_bitmap);
  CHECK(std::ranges::equal(a_map.bool_bitmap, b_map.bool_bitmap));
  CHECK(std::ranges::equal(a_map.vertex_fetch_bitmap, b_map.vertex_fetch_bitmap));
  CHECK(a_map.float_count == b_map.float_count);
  CHECK(a_map.float_dynamic_addressing == b_map.float_dynamic_addressing);
  CHECK(a.GetLabelAddresses() == b.GetLabelAddresses());
  CHECK(a.GetCFPairIndexBound() == b.GetCFPairIndexBound());
  CHECK(a.GetRegisterStaticAddressBound() == b.GetRegisterStaticAddressBound());
  CHECK(a.HasRegisterDynamicAddressing() == b.HasRegisterDynamicAddressing());
  CHECK(a.DoesKillPixels() == b.DoesKillPixels());
  CHECK(a.IsDepthWritten() == b.IsDepthWritten());
  CHECK(a.GetWritesInterpolators() == b.GetWritesInterpolators());
  CHECK(a.GetWritesPointSizeEdgeFlagKillVertex() == b.GetWritesPointSizeEdgeFlagKillVertex());
  CHECK(a.GetWritesColorTargets() == b.GetWritesColorTargets());
  CHECK(a.HasTextureFetchInstructionResults() == b.HasTextureFetchInstructionResults());
  CHECK(a.GetMemExportStreamConstants() == b.GetMemExportStreamConstants());
  CHECK(a.GetMemExportEMWritten() == b.GetMemExportEMWritten());
  CHECK(a.GetMemExportEMPotentiallyWrittenBeforeEnd() ==
        b.GetMemExportEMPotentiallyWrittenBeforeEnd());
}

}  // namespace

REX_TEST_CASE("A destroyed translation is freed and its slot empties", "[gpu][shader]") {
  g_destroyed = 0;
  CountedShader shader(rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size());
  bool is_new = false;
  auto* first = shader.GetOrCreateTranslation(7, &is_new);
  CHECK(is_new);
  CHECK(shader.GetOrCreateTranslation(7, &is_new) == first);
  CHECK_FALSE(is_new);
  CHECK(g_destroyed == 0);
  shader.DestroyTranslation(7);
  CHECK(g_destroyed == 1);
  CHECK(shader.GetTranslation(7) == nullptr);
}

REX_TEST_CASE("A shader frees the translations it still holds", "[gpu][shader]") {
  g_destroyed = 0;
  {
    CountedShader shader(rex::xenos::ShaderType::kPixel, 2, kUcode.data(), kUcode.size());
    shader.GetOrCreateTranslation(1);
    shader.GetOrCreateTranslation(2);
    shader.GetOrCreateTranslation(3);
    CHECK(g_destroyed == 0);
  }
  CHECK(g_destroyed == 3);
}

REX_TEST_CASE("Analysis gives the same results with and without the ucode disassembly",
              "[gpu][shader]") {
  const auto ucode = ControlFlowProgram();
  rex::string::StringBuffer disasm;
  CountedShader with(rex::xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                     std::endian::native);
  CountedShader without(rex::xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                        std::endian::native);
  with.AnalyzeUcode(disasm, {}, true);
  without.AnalyzeUcode(disasm, {}, false);
  CheckSameAnalysis(with, without);
  CHECK_FALSE(with.GetUcodeDisassembly().empty());
  CHECK(without.GetUcodeDisassembly().empty());
  const std::string& text = with.GetUcodeDisassembly();
  for (std::string_view word : {"alloc", "serialize", "call", "ret", "jmp"}) {
    CAPTURE(word);
    REQUIRE(text.find(word) != std::string::npos);
  }
}

REX_TEST_CASE("AnalyzeUcode disassembles only for a dump path or the GPU dev log",
              "[gpu][shader]") {
  const auto ucode = ControlFlowProgram();
  CountedShader shader(rex::xenos::ShaderType::kVertex, 0, ucode.data(), ucode.size(),
                       std::endian::native);
  rex::string::StringBuffer disasm;

  const rex::log::LogCategory* const gpu_log[] = {&rex::log::gpu};
  rex::ScopeGuard remove_category;
  if (REX_LOGGER().AddCategories(gpu_log)) {
    remove_category = rex::ScopeGuard([&gpu_log] { REX_LOGGER().RemoveCategories(gpu_log); });
  }
  auto gpu_level = REX_SETTINGS().Find("log.categories.gpu");
  REQUIRE(gpu_level);
  rex::ScopeGuard restore_level([old_level = (*gpu_level)->GetText()] {
    if (!REX_SETTINGS().SetText("log.categories.gpu", old_level)) {
      std::fprintf(stderr, "gpu log level reset failed\n");
    }
  });

  SECTION("the GPU log below dev") {
    REQUIRE(REX_SETTINGS().SetText("log.categories.gpu", "info"));
    REQUIRE_FALSE(rex::log::gpu.IsEnabled(rex::log::Level::kDev));
    shader.AnalyzeUcode(disasm, {});
    REQUIRE(shader.IsUcodeAnalyzed());
    CHECK(shader.GetUcodeDisassembly().empty());
  }

  SECTION("the GPU dev log") {
    REQUIRE(REX_SETTINGS().SetText("log.categories.gpu", "dev"));
    REQUIRE(rex::log::gpu.IsEnabled(rex::log::Level::kDev));
    shader.AnalyzeUcode(disasm, {});
    REQUIRE(shader.IsUcodeAnalyzed());
    CHECK_FALSE(shader.GetUcodeDisassembly().empty());
  }

  SECTION("a dump path") {
    REQUIRE(REX_SETTINGS().SetText("log.categories.gpu", "info"));
    const rex::test::TempFolder dump_folder("rex_shader_dump_");
    shader.AnalyzeUcode(disasm, rex::string::PathToUTF8(dump_folder.path), false);
    REQUIRE(shader.IsUcodeAnalyzed());
    CHECK_FALSE(shader.GetUcodeDisassembly().empty());
  }
}
