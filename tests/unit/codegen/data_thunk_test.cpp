/**
 * @file        tests/unit/codegen/data_thunk_test.cpp
 *
 * @copyright   Copyright (c) 2026 ReXGlue Contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "code_image.h"
#include "rex_test.h"
#include "temp_folder.h"

#include <format>
#include <string>
#include <vector>

namespace {

using rex::i32;
using rex::u32;

constexpr u32 kBlr = 0x4E800020;
constexpr u32 kLiR3One = 0x38600001;

constexpr u32 Address(u32 index) {
  return rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset + index * 4;
}

constexpr u32 Branch(u32 from_index, u32 to_index) {
  return 0x48000000 |
         ((static_cast<i32>(to_index) - static_cast<i32>(from_index)) * 4 & 0x03FFFFFC);
}

// xstart at 0; a function at 1 whose PDATA extent also holds a `b` back to its entry at index 3,
// after `before_stub` at index 2. Nothing branches to the stub; only the data word may point at it.
std::string Generate(u32 before_stub, std::vector<u32> rdata) {
  const std::vector<u32> words = {kBlr, kLiR3One, before_stub, Branch(3, 1)};
  const rex::test::PDataEntry pdata[] = {{Address(0), 1}, {Address(1), 3}};
  rex::test::TempFolder folder;
  const auto result = rex::test::GenerateFromImage(
      folder, rex::test::BuildCodeImage(words, pdata, rdata), {});
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  return rex::test::ReadGeneratedTree(folder.path / "generated" / "entry");
}

bool DefinesStub(const std::string& tree) {
  return tree.find(std::format("DEFINE_REX_FUNC(sub_{:08X})", Address(3))) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("A branch thunk that only a data pointer reaches is a function",
              "[codegen][discover]") {
  CHECK(DefinesStub(Generate(kBlr, {Address(3)})));
}

REX_TEST_CASE("A branch thunk with no data pointer stays inside its function",
              "[codegen][discover]") {
  CHECK_FALSE(DefinesStub(Generate(kBlr, {})));
}

REX_TEST_CASE("A data pointer to a branch reached by fall-through is not a thunk",
              "[codegen][discover]") {
  CHECK_FALSE(DefinesStub(Generate(kLiR3One, {Address(3)})));
}
