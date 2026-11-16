// SPDX-License-Identifier: 0BSD
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cctype>
#include <string>

#include <rex/xam/join_code.h>

namespace code = rex::system::join_code;

TEST_CASE("Join codes round trip and accept player input", "[join_code]") {
  constexpr std::array<uint32_t, 4> addresses = {0x00000000u, 0xC0000201u, 0x08080808u,
                                                 0xFFFFFFFFu};
  for (uint32_t address : addresses) {
    const std::string display = code::Make(address);
    CAPTURE(address, display);
    REQUIRE(display.size() == 9);
    CHECK(display[4] == '-');
    uint32_t decoded = 0;
    CHECK(code::Read(display, &decoded) == code::Result::kOk);
    CHECK(decoded == address);
    std::string plain = code::Plain(address);
    for (char& c : plain) {
      c = char(std::tolower(static_cast<unsigned char>(c)));
    }
    CHECK(code::Read(" \t" + plain + " ", &decoded) == code::Result::kOk);
    CHECK(decoded == address);
  }
}

TEST_CASE("Join code aliases and errors", "[join_code]") {
  std::string with_aliases = code::Plain(0x12345678);
  bool replaced_zero = false;
  bool replaced_one = false;
  for (char& c : with_aliases) {
    if (c == '0') {
      c = 'O';
      replaced_zero = true;
    } else if (c == '1') {
      c = replaced_one ? 'L' : 'I';
      replaced_one = true;
    }
  }
  REQUIRE(replaced_zero);
  REQUIRE(replaced_one);
  uint32_t decoded = 0;
  CHECK(code::Read(with_aliases, &decoded) == code::Result::kOk);
  CHECK(decoded == 0x12345678u);
  CHECK(code::Digit('o') == 0);
  CHECK(code::Digit('I') == 1);
  CHECK(code::Digit('l') == 1);
  CHECK(code::Read("0000-000U", nullptr) == code::Result::kCharacter);
  CHECK(code::Read("0000000", nullptr) == code::Result::kLength);
  CHECK(code::Read("000000000", nullptr) == code::Result::kLength);
  CHECK(code::Read("0000000U0", nullptr) == code::Result::kCharacter);
  CHECK(code::Read("00000000", nullptr) == code::Result::kChecksum);
  CHECK(std::string(code::Describe(code::Result::kLength)).find("8 letters and digits") !=
        std::string::npos);
}

TEST_CASE("Join code CRC detects every one-digit substitution", "[join_code]") {
  const std::string valid = code::Plain(0xC0000201);
  for (size_t position = 0; position < valid.size(); ++position) {
    for (char replacement : std::string(code::kAlphabet)) {
      if (replacement == valid[position]) {
        continue;
      }
      std::string changed = valid;
      changed[position] = replacement;
      CAPTURE(position, replacement, changed);
      CHECK(code::Read(changed, nullptr) == code::Result::kChecksum);
    }
  }
}

TEST_CASE("Join code CRC detects adjacent transpositions", "[join_code]") {
  for (uint32_t address : {0x00000000u, 0xC0000201u, 0x08080808u, 0xFFFFFFFFu, 0x12345678u}) {
    const std::string valid = code::Plain(address);
    for (size_t i = 0; i + 1 < valid.size(); ++i) {
      if (valid[i] == valid[i + 1]) {
        continue;
      }
      std::string changed = valid;
      std::swap(changed[i], changed[i + 1]);
      CAPTURE(valid, changed);
      CHECK(code::Read(changed, nullptr) == code::Result::kChecksum);
    }
  }
}
