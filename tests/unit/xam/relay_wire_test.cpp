// SPDX-License-Identifier: 0BSD
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

#include <rex/xam/join_code.h>
#include <rex/xam/relay_wire.h>

namespace wire = rex::system::relay_wire;

namespace {

wire::Message Sample(uint8_t role, uint8_t count) {
  wire::Message message;
  message.role = role;
  message.session = 0x0123456789ABCDEFull;
  message.public_ip = 0xC0000201u;
  message.count = count;
  for (size_t i = 0; i < count; ++i) {
    message.endpoints[i] = {uint16_t(31000 + i), uint32_t(0x08080808u + i),
                            uint16_t(40000 + i), uint8_t(i & 1)};
  }
  return message;
}

}  // namespace

TEST_CASE("Relay hash primitives match published definitions", "[relay_wire]") {
  CHECK(wire::Mix(0) == 0xE220A8397B1DCDAFull);
  CHECK(wire::Hex64(0x0123456789ABCDEFull) == "0123456789abcdef");
  CHECK(wire::Hash64("") == wire::Mix(0xCBF29CE484222325ull));
  CHECK(wire::Hash64("a") == wire::Mix(0xAF63DC4C8601EC8Cull));
  CHECK(wire::Hash64("foobar") == wire::Mix(0x85944171F73967E8ull));
}

TEST_CASE("Relay topics are stable and role-specific", "[relay_wire]") {
  const std::string code = rex::system::join_code::Plain(0xC0000201);
  const std::string base = wire::Topic(code);
  REQUIRE(base.size() == 26);
  CHECK(base.starts_with("bo2zmnx/1/"));
  CHECK(std::all_of(base.begin() + 9, base.end(),
                    [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
  CHECK(wire::HostTopic(code) == base + "/host");
  CHECK(wire::JoinTopic(code) == base + "/join");
}

TEST_CASE("Relay messages round trip every endpoint count and role", "[relay_wire]") {
  const std::string code = rex::system::join_code::Plain(0xC0000201);
  for (uint8_t role : {1, 2}) {
    for (uint8_t count = 0; count <= 4; ++count) {
      const wire::Message message = Sample(role, count);
      const auto encoded = wire::Encode(message, code, 0xFEDCBA9876543210ull);
      REQUIRE(encoded.size() == 28 + 9 * count);
      const auto decoded = wire::Decode(encoded, code);
      REQUIRE(decoded);
      CHECK(*decoded == message);
    }
  }
}

TEST_CASE("Relay encryption is an involution and nonces change packets", "[relay_wire]") {
  const std::string code = rex::system::join_code::Plain(0x08080808);
  const auto message = Sample(1, 4);
  const auto first = wire::Encode(message, code, 1);
  const auto second = wire::Encode(message, code, 2);
  CHECK(first != second);
  CHECK(wire::Decode(first, code) == message);
  CHECK(wire::Decode(second, code) == message);
  std::vector<uint8_t> bytes = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i'};
  const auto original = bytes;
  wire::Crypt(bytes.data(), bytes.size(), code, 99);
  CHECK(bytes != original);
  wire::Crypt(bytes.data(), bytes.size(), code, 99);
  CHECK(bytes == original);
}

TEST_CASE("Relay decoder rejects malformed and altered messages", "[relay_wire]") {
  const std::string code = rex::system::join_code::Plain(0xC0000201);
  const auto encoded = wire::Encode(Sample(2, 3), code, 7);
  CHECK_FALSE(wire::Decode(encoded, rex::system::join_code::Plain(0xC0000202)));
  for (size_t i = 10; i < encoded.size(); ++i) {
    auto changed = encoded;
    changed[i] ^= 1;
    CHECK_FALSE(wire::Decode(changed, code));
  }
  auto changed = encoded;
  changed[0] = 0;
  CHECK_FALSE(wire::Decode(changed, code));
  changed = encoded;
  changed[1] = 2;
  CHECK_FALSE(wire::Decode(changed, code));
  CHECK_FALSE(wire::Decode(encoded.data(), encoded.size() - 1, code));
  CHECK_FALSE(wire::Decode(encoded.data(), 27, code));
  CHECK_FALSE(wire::Decode(std::vector<uint8_t>(257), code));
  auto message = Sample(1, 0);
  message.count = 5;
  CHECK(wire::Encode(message, code, 1).empty());
  message = Sample(0, 0);
  CHECK(wire::Encode(message, code, 1).empty());
  message = Sample(3, 0);
  CHECK(wire::Encode(message, code, 1).empty());
}
