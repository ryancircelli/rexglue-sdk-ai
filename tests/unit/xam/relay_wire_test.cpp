// SPDX-License-Identifier: 0BSD
#include "rex_test.h"

#include <algorithm>
#include <string>
#include <vector>

#include <rex/xam/join_code.h>
#include <rex/xam/relay_wire.h>

namespace wire = rex::xam::relay_wire;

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

REX_TEST_CASE("Relay hash primitives match published definitions", "[relay_wire]") {
  CHECK(wire::Mix(0) == 0xE220A8397B1DCDAFull);
  CHECK(wire::Hex64(0x0123456789ABCDEFull) == "0123456789abcdef");
  CHECK(wire::Hash64("") == wire::Mix(0xCBF29CE484222325ull));
  CHECK(wire::Hash64("a") == wire::Mix(0xAF63DC4C8601EC8Cull));
  CHECK(wire::Hash64("foobar") == wire::Mix(0x85944171F73967E8ull));
}

REX_TEST_CASE("Relay topics are stable and role-specific", "[relay_wire]") {
  const std::string code = rex::xam::join_code::Plain(0xC0000201);
  const std::string base = wire::Topic(code);
  REQUIRE(base.size() == 26);
  CHECK(base.starts_with("bo2zmnx/1/"));
  CHECK(std::all_of(base.begin() + 10, base.end(),
                    [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
  CHECK(wire::HostTopic(code) == base + "/host");
  CHECK(wire::JoinTopic(code) == base + "/join");
}

REX_TEST_CASE("Relay messages round trip every endpoint count and role", "[relay_wire]") {
  const std::string code = rex::xam::join_code::Plain(0xC0000201);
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

REX_TEST_CASE("Relay encryption is an involution and nonces change packets", "[relay_wire]") {
  const std::string code = rex::xam::join_code::Plain(0x08080808);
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

REX_TEST_CASE("Relay decoder rejects malformed and altered messages", "[relay_wire]") {
  const std::string code = rex::xam::join_code::Plain(0xC0000201);
  const auto encoded = wire::Encode(Sample(2, 3), code, 7);
  CHECK_FALSE(wire::Decode(encoded, rex::xam::join_code::Plain(0xC0000202)));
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

namespace {

std::vector<uint8_t> Hex(std::string_view text) {
  std::vector<uint8_t> bytes;
  for (size_t i = 0; i + 1 < text.size(); i += 2) {
    const auto digit = [](char c) -> uint8_t {
      if (c >= '0' && c <= '9') return uint8_t(c - '0');
      if (c >= 'a' && c <= 'f') return uint8_t(c - 'a' + 10);
      return uint8_t(c - 'A' + 10);
    };
    bytes.push_back(uint8_t(digit(text[i]) << 4 | digit(text[i + 1])));
  }
  return bytes;
}

}  // namespace

REX_TEST_CASE("Relay wire matches original-build golden messages", "[relay_wire]") {
  CHECK(wire::Hex64(wire::Hash64("")) == "c3817c016ba4ff30");
  CHECK(wire::Topic("R00040ET") == "bo2zmnx/1/504a1db350b19879");
  wire::Message host;
  host.role = 1;
  host.session = 0x1122334455667788ull;
  host.public_ip = 0xC0000201u;
  host.count = 4;
  host.endpoints[0] = {31000, 0xCB007109u, 41000, 1};
  host.endpoints[1] = {31001, 0xCB007109u, 41001, 0};
  host.endpoints[2] = {31002, 0xC6336414u, 51002, 1};
  host.endpoints[3] = {0, 0xC0A80132u, 0, 0};
  const auto host_wire = Hex(
      "42010102030405060708712f497d615cb723d26dc668f76bb26e128481220694cb99ac9b4e1dbee01517"
      "ddcd6dc12ac156b17dd88bfd5c0eb05b916d950f6296");
  CHECK(wire::Encode(host, "R00040ET", 0x0102030405060708ull) == host_wire);
  CHECK(wire::Decode(host_wire, "R00040ET") == host);

  wire::Message joiner;
  joiner.role = 2;
  joiner.session = 0xFFEEDDCCBBAA0099ull;
  joiner.public_ip = 0x08080808u;
  const auto joiner_wire =
      Hex("4201102030405060708055201bef285d3bbf9dbed6b9bd6ec281376a");
  CHECK(wire::Encode(joiner, "R00040ET", 0x1020304050607080ull) == joiner_wire);
  CHECK(wire::Decode(joiner_wire, "R00040ET") == joiner);
}
