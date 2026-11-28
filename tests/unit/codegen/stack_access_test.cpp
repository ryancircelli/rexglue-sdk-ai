/**
 * @file        tests/unit/codegen/stack_access_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "code_image.h"
#include "rex_test.h"
#include "temp_folder.h"

#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace {

using rex::u32;

constexpr u32 kBlr = 0x4E800020;
constexpr u32 kLwzR3FromR1 = 0x80610008;
constexpr u32 kStwR3ToR1 = 0x90610008;
constexpr u32 kStwuR1 = 0x9421FFC0;
constexpr u32 kLfdF1FromR1 = 0xC8210010;
constexpr u32 kLwzxR3FromR1 = 0x7C61202E;
constexpr u32 kLwzR3FromR4 = 0x80640008;

std::string Generate(const std::vector<u32>& words) {
  const rex::test::PDataEntry pdata[] = {
      {rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset,
       static_cast<u32>(words.size())}};
  rex::test::TempFolder folder;
  const auto result =
      rex::test::GenerateFromImage(folder, rex::test::BuildCodeImage(words, pdata), "");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const auto tree = rex::test::ReadGeneratedTree(folder.path / "generated" / "entry");
  const auto begin = tree.find("DEFINE_REX_FUNC(xstart)");
  REQUIRE(begin != std::string::npos);
  return tree.substr(begin, tree.find("\n}\n", begin) - begin);
}

bool Has(const std::string& tree, std::string_view text) {
  return tree.find(text) != std::string::npos;
}

constexpr u32 DForm(u32 op, u32 rt, u32 ra) {
  return op << 26 | rt << 21 | ra << 16 | 8;
}
constexpr u32 XForm(u32 xo, u32 rt, u32 ra) {
  return 31u << 26 | rt << 21 | ra << 16 | 5u << 11 | xo << 1;
}

// r1-based emission with the stack macros renamed back and r1 renamed to r4 must equal the
// r4-based emission: only the macro changes, update forms still write rA.
void CheckOnlyMacroDiffers(u32 r1_word, u32 r4_word) {
  const auto stack = Generate({r1_word, kBlr});
  INFO(stack);
  CHECK(Has(stack, "REX_STACK_"));
  const auto plain = Generate({r4_word, kBlr});
  CHECK_FALSE(Has(plain, "REX_STACK_"));
  auto normal = std::regex_replace(stack, std::regex("REX_STACK_"), "REX_");
  normal = std::regex_replace(normal, std::regex("\\br1\\b"), "r4");
  CHECK(normal == plain);
}

}  // namespace

REX_TEST_CASE("A load through r1 uses the stack macro", "[codegen][stack]") {
  const auto tree = Generate({kLwzR3FromR1, kBlr});
  CHECK(Has(tree, "REX_STACK_LOAD_U32"));
  CHECK_FALSE(Has(tree, "(REX_LOAD_U32"));
}

REX_TEST_CASE("A write through r1 uses the stack macro", "[codegen][stack]") {
  const auto tree = Generate({kStwR3ToR1, kBlr});
  CHECK(Has(tree, "REX_STACK_STORE_U32"));
}

REX_TEST_CASE("An update write through r1 uses the stack macro", "[codegen][stack]") {
  const auto tree = Generate({kStwuR1, kBlr});
  CHECK(Has(tree, "REX_STACK_STORE_U32"));
}

REX_TEST_CASE("A float load through r1 uses the stack macro", "[codegen][stack]") {
  const auto tree = Generate({kLfdF1FromR1, kBlr});
  CHECK(Has(tree, "REX_STACK_LOAD_U64"));
}

REX_TEST_CASE("An indexed load with r1 as the base uses the stack macro", "[codegen][stack]") {
  const auto tree = Generate({kLwzxR3FromR1, kBlr});
  CHECK(Has(tree, "REX_STACK_LOAD_U32"));
}

REX_TEST_CASE("A load through another base keeps the offset form", "[codegen][stack]") {
  const auto tree = Generate({kLwzR3FromR4, kBlr});
  CHECK(Has(tree, "REX_LOAD_U32"));
  CHECK_FALSE(Has(tree, "REX_STACK_LOAD"));
}

REX_TEST_CASE("Update and multiple-word D-form ops through r1 use the stack macro",
              "[codegen][stack]") {
  // lhau, lfsu, lfdu, stfsu, stfdu, then stmw r30
  for (u32 op : {43u, 49u, 51u, 53u, 55u}) {
    CheckOnlyMacroDiffers(DForm(op, 3, 1), DForm(op, 3, 4));
  }
  CheckOnlyMacroDiffers(DForm(47, 30, 1), DForm(47, 30, 4));
}

REX_TEST_CASE("Update and byte-reverse X-form ops with r1 as rA use the stack macro",
              "[codegen][stack]") {
  // lwaux, lhaux, lwbrx, lfsux, lfdux, stfsux, stfdux, lhbrx
  for (u32 xo : {373u, 375u, 534u, 567u, 631u, 695u, 759u, 790u}) {
    CheckOnlyMacroDiffers(XForm(xo, 3, 1), XForm(xo, 3, 4));
  }
}

REX_TEST_CASE("mtfsf with mask 1 writes FPSCR field 7, the rounding mode", "[codegen][fpscr]") {
  constexpr u32 kMtfsf1F1 = 63u << 26 | 1u << 17 | 1u << 11 | 711u << 1;  // mtfsf 1, f1
  const auto tree = Generate({kMtfsf1F1, kBlr});
  INFO(tree);
  CHECK(Has(tree, "& 0x0000000F)"));
  CHECK(Has(tree, "& 0xFFFFFFF0)"));
}
