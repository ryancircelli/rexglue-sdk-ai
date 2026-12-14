/**
 * @file        tests/unit/codegen/disasm_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstring>
#include <string_view>

#include "codegen/ppc/disasm.h"

REX_TEST_CASE("Disassemble decodes nothing from a size above the int range", "[codegen][disasm]") {
  const std::array<rex::u8, 4> nop{0x60, 0x00, 0x00, 0x00};
  ppc_insn insn{};
  CHECK(rex::codegen::detail::Disassemble(nop.data(), 4, 0x82000000, insn) == 4);
  CHECK(rex::codegen::detail::Disassemble(nop.data(), 0x80000000, 0x82000000, insn) == 0);
}

REX_TEST_CASE("Fast PPC disassembler matches binutils decode_insn_ppc", "[codegen][disasm][ppc]") {
  constexpr std::array<rex::u32, 16> kWords = {
      0x60000000u,  // nop
      0x4E800020u,  // blr
      0x38600001u,  // li r3, 1
      0x3C608200u,  // lis r3, -32256
      0x80610010u,  // lwz r3, 16(r1)
      0x9061FFF0u,  // stw r3, -16(r1)
      0x7C642A14u,  // add r3, r4, r5
      0x7C642A15u,  // add. r3, r4, r5
      0x48000010u,  // b +0x10 (relative)
      0x48000011u,  // bl +0x10 (relative)
      0x419E0008u,  // beq cr7, +8 (CR bit)
      0x2C030000u,  // cmpwi r3, 0
      0xFC22182Au,  // fadd f1, f2, f3
      0x1022180Au,  // vaddfp v1, v2, v3
      0x00000000u,  // invalid (.long 0x0)
      0xFFFFFFFFu,  // invalid (.long 0xffffffff)
  };

  disassemble_info info{};
  INIT_DISASSEMBLE_INFO(info, stdout, fprintf);
  info.arch = bfd_arch_powerpc;
  info.endian = BFD_ENDIAN_BIG;
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  info.private_data = reinterpret_cast<void*>(rex::codegen::detail::kXenonDialect);

  constexpr rex::u64 kAddr = 0x82012340ull;
  for (rex::u32 word : kWords) {
    const std::array<rex::u8, 4> bytes = {
        static_cast<rex::u8>(word >> 24),
        static_cast<rex::u8>(word >> 16),
        static_cast<rex::u8>(word >> 8),
        static_cast<rex::u8>(word),
    };

    ppc_insn ref{};
    info.buffer = const_cast<bfd_byte*>(bytes.data());
    info.buffer_vma = kAddr;
    info.buffer_length = 4;
    REQUIRE(decode_insn_ppc(kAddr, &info, &ref) == 4);

    ppc_insn fast{};
    REQUIRE(rex::codegen::detail::Disassemble(bytes.data(), 4, kAddr, fast) == 4);

    CHECK(fast.instruction == ref.instruction);
    CHECK(fast.opcode == ref.opcode);
    CHECK(std::string_view{fast.op_str} == std::string_view{ref.op_str});
    CHECK(std::memcmp(fast.operands, ref.operands, sizeof(ref.operands)) == 0);

    ppc_insn notext{};
    REQUIRE(rex::codegen::detail::DisassembleNoText(bytes.data(), 4, kAddr, notext) == 4);
    CHECK(notext.instruction == ref.instruction);
    CHECK(notext.opcode == ref.opcode);
    CHECK(std::memcmp(notext.operands, ref.operands, sizeof(ref.operands)) == 0);
    CHECK(notext.op_str[0] == '\0');
  }
}
