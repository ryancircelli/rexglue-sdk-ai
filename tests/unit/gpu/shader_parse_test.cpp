// SPDX-License-Identifier: 0BSD
// ALU microcode parsing checks for fixes ported from Xenia Canary
// (BSD-3-Clause).

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/string/text.h>

using namespace rex::gpu::v10;

namespace {

// Vector op on r0, r0, r0 and scalar adds on r0 (identity swizzles).
ParsedAluInstruction ParseWithVectorOp(ucode::AluVectorOpcode vector_opcode) {
  uint32_t words[3] = {
      (0xFu << 16) | (1u << 20) |  // vector and scalar write masks
          (uint32_t(ucode::AluScalarOpcode::kAdds) << 26),
      0,  // identity swizzles
      (uint32_t(vector_opcode) << 24) | (7u << 29),  // all sources are temps
  };
  ucode::AluInstruction op;
  std::memcpy(&op, words, sizeof(op));
  ParsedAluInstruction instr;
  ParseAluInstruction(op, xenos::ShaderType::kVertex, instr);
  return instr;
}

}  // namespace

// 92ada8ebc: scalar `b` is Z, not X, when the vector op also reads source 3.
TEST_CASE("Two-component scalar b follows the vector operand count", "[shader]") {
  ParsedAluInstruction mad = ParseWithVectorOp(ucode::AluVectorOpcode::kMad);
  REQUIRE(mad.scalar_operand_count == 1);
  CHECK(mad.scalar_operands[0].components[0] == SwizzleSource::kW);
  CHECK(mad.scalar_operands[0].components[1] == SwizzleSource::kZ);

  ParsedAluInstruction add = ParseWithVectorOp(ucode::AluVectorOpcode::kAdd);
  REQUIRE(add.scalar_operand_count == 1);
  CHECK(add.scalar_operands[0].components[0] == SwizzleSource::kW);
  CHECK(add.scalar_operands[0].components[1] == SwizzleSource::kX);
}

// b319ecd12f (#766): Metal Shader::AnalyzeUcode skips disassembly formatting
// when disassemble is false and produces identical analysis metadata.
TEST_CASE("Metal AnalyzeUcode matches with and without disassembly", "[shader]") {
  // Single exec_end running one ALU add (r1.xyzw = r0 + c2).
  std::vector<uint32_t> ucode(6, 0);
  ucode[0] = 1u | (1u << 12);
  ucode[1] = (uint32_t(1) << 9) | (uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12);
  ucode[3] = 1u | (0b1111u << 16) | (uint32_t(ucode::AluScalarOpcode::kRetainPrev) << 26);
  ucode[5] = 0u | (2u << 8) | (0u << 16) |
             (uint32_t(ucode::AluVectorOpcode::kAdd) << 24) | (1u << 29) | (0u << 30) |
             (1u << 31);

  Shader with_disasm(xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                     std::endian::native);
  Shader without_disasm(xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                        std::endian::native);
  rex::string::StringBuffer buf;
  with_disasm.AnalyzeUcode(buf, true);
  without_disasm.AnalyzeUcode(buf, false);

  REQUIRE(with_disasm.is_ucode_analyzed());
  REQUIRE(without_disasm.is_ucode_analyzed());
  CHECK_FALSE(with_disasm.ucode_disassembly().empty());
  CHECK(without_disasm.ucode_disassembly().empty());
  CHECK(with_disasm.constant_register_map().float_count ==
        without_disasm.constant_register_map().float_count);
  CHECK(std::ranges::equal(with_disasm.constant_register_map().float_bitmap,
                           without_disasm.constant_register_map().float_bitmap));
  CHECK(with_disasm.cf_pair_index_bound() == without_disasm.cf_pair_index_bound());
  CHECK(with_disasm.register_static_address_bound() ==
        without_disasm.register_static_address_bound());
}
