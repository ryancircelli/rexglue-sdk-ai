/**
 * @file        tests/unit/rexglue/test_spec_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "rexglue/command/test_spec.h"

namespace {

rex::Result<std::vector<rexglue::cli::TestSpec>> TryParse(const std::string& text) {
  static const std::unordered_map<std::string, std::string> kSymbols = {
      {"test_a", "fn_a"}, {"test_b", "fn_b"}, {"test_c", "fn_c"}};
  std::istringstream in(text);
  return rexglue::cli::ParseTestSpecs(in, kSymbols);
}

std::vector<rexglue::cli::TestSpec> Parse(const std::string& text) {
  auto specs = TryParse(text);
  REQUIRE(specs);
  return *specs;
}

}  // namespace

REX_TEST_CASE("A test separated by a blank line registers", "[rexglue][test_spec]") {
  const auto specs = Parse(
      "test_a:\n  #_ REGISTER_IN r3 1\n  blr\n  #_ REGISTER_OUT r3 1\n\n"
      "test_b:\n  #_ REGISTER_IN r3 2\n  blr\n  #_ REGISTER_OUT r3 2\n");
  REQUIRE(specs.size() == 2);
  CHECK(specs[0].name == "test_a");
  CHECK(specs[1].name == "test_b");
}

REX_TEST_CASE("A label right after an output block registers its own test",
              "[rexglue][test_spec]") {
  const auto specs = Parse(
      "test_a:\n  #_ REGISTER_IN r3 1\n  blr\n  #_ REGISTER_OUT r3 1\n"
      "test_b:\n  #_ REGISTER_IN r3 2\n  blr\n  #_ REGISTER_OUT r3 2\n"
      "test_c:\n  #_ REGISTER_IN r3 3\n  blr\n  #_ REGISTER_OUT r3 3\n");
  REQUIRE(specs.size() == 3);
  CHECK(specs[0].symbol == "fn_a");
  CHECK(specs[1].symbol == "fn_b");
  CHECK(specs[2].symbol == "fn_c");
  CHECK(specs[1].inputs[0].value == "2");
  CHECK(specs[1].outputs[0].value == "2");
}

REX_TEST_CASE("A plain comment in the body does not end the test", "[rexglue][test_spec]") {
  const auto specs = Parse(
      "test_a:\n  # a remark about the test\n  li r5, 0x30\n  #a remark with no space\n  blr\n"
      "  #_ REGISTER_OUT r5 0x30\n  #_ REGISTER_OUT r7 0x06\n");
  REQUIRE(specs.size() == 1);
  REQUIRE(specs[0].outputs.size() == 2);
  CHECK(specs[0].outputs[0].reg == "r5");
  CHECK(specs[0].outputs[1].value == "0x06");
}

REX_TEST_CASE("A directive with a space after the comment mark is not read",
              "[rexglue][test_spec]") {
  const auto specs = Parse("test_a:\n  # _ REGISTER_IN r3 1\n  blr\n  # _ REGISTER_OUT r3 1\n");
  CHECK(specs.empty());
}

REX_TEST_CASE("A test label with no emitted function is an error", "[rexglue][test_spec]") {
  const auto specs = TryParse(
      "test_a:\n  #_ REGISTER_OUT r3 1\n  blr\n"
      "test_missing:\n  #_ REGISTER_OUT r3 2\n  blr\n");
  REQUIRE_FALSE(specs);
  CHECK(specs.error().message.find("test_missing") != std::string::npos);
}

REX_TEST_CASE("A label that is not a test falls through to the test above",
              "[rexglue][test_spec]") {
  const auto specs =
      Parse("test_a:\n  #_ REGISTER_IN r3 1\n  beq skip\nskip:\n  blr\n  #_ REGISTER_OUT r3 1\n");
  REQUIRE(specs.size() == 1);
  CHECK(specs[0].outputs.size() == 1);
}

REX_TEST_CASE("Memory directives accept byte and word oriented hex", "[rexglue][test_spec][ppc]") {
  const auto specs = Parse(
      "test_a:\n  #_ MEMORY_IN 0x10001050 01020304 05060708\n"
      "  #_ MEMORY_OUT 10001058 0a 0b 0c 0d\n  blr\n");
  REQUIRE(specs.size() == 1);
  REQUIRE(specs[0].mem_inputs.size() == 1);
  CHECK(specs[0].mem_inputs[0].address == "10001050");
  CHECK(specs[0].mem_inputs[0].data == std::vector<rex::u8>{1, 2, 3, 4, 5, 6, 7, 8});
  REQUIRE(specs[0].mem_outputs.size() == 1);
  CHECK(specs[0].mem_outputs[0].data == std::vector<rex::u8>{10, 11, 12, 13});
}

REX_TEST_CASE("XER operands and Xenia memory annotations are preserved",
              "[rexglue][test_spec][ppc][canary]") {
  const auto specs = Parse(
      "test_a:\n  #_ REGISTER_IN xer 0xE0000000\n"
      "  #_ MEMORY_IN 0x10001050 [01, 02]\n"
      "  #_ REGISTER_OUT xer 0xA0000000\n  blr\n");
  REQUIRE(specs.size() == 1);
  REQUIRE(specs[0].inputs.size() == 1);
  CHECK(specs[0].inputs[0].reg == "xer");
  CHECK(specs[0].inputs[0].value == "E0000000");
  CHECK(specs[0].outputs[0].value == "A0000000");
  REQUIRE(specs[0].mem_inputs.size() == 1);
  CHECK(specs[0].mem_inputs[0].address == "10001050");
  CHECK(specs[0].mem_inputs[0].data == std::vector<rex::u8>{0x01, 0x02});
}

REX_TEST_CASE("Malformed memory expectations are rejected with a source line",
              "[rexglue][test_spec][ppc][canary]") {
  auto specs = TryParse("test_a:\n  #_ MEMORY_OUT 0x10001050 123\n  blr\n");
  REQUIRE_FALSE(specs);
  CHECK(specs.error().message.find("line 2") != std::string::npos);
  CHECK(specs.error().message.find("malformed memory expectation") != std::string::npos);
}
