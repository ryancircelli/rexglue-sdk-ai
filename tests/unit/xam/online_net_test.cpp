// SPDX-License-Identifier: 0BSD
#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include <rex/xam/relay_wire.h>
#include "xam/online_net.h"

namespace net = rex::xam::online::net;
namespace wire = rex::xam::relay_wire;

namespace {

constexpr std::array<uint8_t, 12> kTransaction = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

void Attribute(std::vector<uint8_t>& packet, uint16_t type, uint32_t ip, uint16_t port,
               uint8_t family = 1) {
  wire::Append16(packet, type);
  wire::Append16(packet, 8);
  packet.push_back(0);
  packet.push_back(family);
  wire::Append16(packet, port);
  wire::Append32(packet, ip);
}

std::vector<uint8_t> Response() {
  auto packet = net::StunRequest(kTransaction);
  packet[0] = 0x01;
  packet[1] = 0x01;
  return {packet.begin(), packet.end()};
}

void Finish(std::vector<uint8_t>& packet) {
  const uint16_t length = uint16_t(packet.size() - 20);
  packet[2] = uint8_t(length >> 8);
  packet[3] = uint8_t(length);
}

}  // namespace

REX_TEST_CASE("STUN parses XOR and plain mapped addresses", "[online_net]") {
  auto packet = Response();
  Attribute(packet, 0x0020, 0x08080808u ^ net::kStunCookie, 54321 ^ 0x2112);
  Finish(packet);
  auto mapped = net::ParseStunResponse(packet.data(), packet.size(), kTransaction);
  REQUIRE(mapped);
  CHECK(mapped->ip == 0x08080808u);
  CHECK(mapped->port == 54321);

  packet = Response();
  Attribute(packet, 0x0001, 0xC0000201u, 40000);
  Finish(packet);
  mapped = net::ParseStunResponse(packet.data(), packet.size(), kTransaction);
  REQUIRE(mapped);
  CHECK(mapped->ip == 0xC0000201u);
  CHECK(mapped->port == 40000);
}

REX_TEST_CASE("STUN prefers XOR regardless of attribute order", "[online_net]") {
  auto packet = Response();
  Attribute(packet, 0x0020, 0x08080808u ^ net::kStunCookie, 1234 ^ 0x2112);
  Attribute(packet, 0x0001, 0x01020304u, 4321);
  Finish(packet);
  auto mapped = net::ParseStunResponse(packet.data(), packet.size(), kTransaction);
  REQUIRE(mapped);
  CHECK(mapped->ip == 0x08080808u);
  CHECK(mapped->port == 1234);
}

REX_TEST_CASE("STUN rejects wrong transactions, errors, and non-IPv4 attributes", "[online_net]") {
  auto packet = Response();
  Attribute(packet, 0x0001, 0xC0000201u, 40000, 2);
  Finish(packet);
  CHECK_FALSE(net::ParseStunResponse(packet.data(), packet.size(), kTransaction));
  auto wrong = kTransaction;
  wrong[0] = 99;
  CHECK_FALSE(net::ParseStunResponse(packet.data(), packet.size(), wrong));
  packet[1] = 0x11;
  CHECK_FALSE(net::ParseStunResponse(packet.data(), packet.size(), kTransaction));
}

REX_TEST_CASE("MQTT CONNECT includes a retained empty will only for a host", "[online_net]") {
  const auto plain = net::MqttConnect("bzn0123456789abcdef");
  const std::vector<uint8_t> expected = {
      0x10, 0x1F, 0x00, 0x04, 'M', 'Q', 'T', 'T', 4, 0x02, 0x00, 0x1E,
      0x00, 0x13, 'b', 'z', 'n', '0', '1', '2', '3', '4', '5', '6', '7',
      '8',  '9',  'a',  'b',  'c', 'd', 'e', 'f'};
  CHECK(plain == expected);
  const auto host = net::MqttConnect("bzn0123456789abcdef", "topic/host");
  CHECK(host[9] == 0x26);
  CHECK(std::search(host.begin(), host.end(), std::begin("topic/host") - 0,
                    std::end("topic/host") - 1) != host.end());
  CHECK(host.back() == 0);
  CHECK(host[host.size() - 2] == 0);
}

REX_TEST_CASE("MQTT builders encode subscribe and retained publish", "[online_net]") {
  const auto subscribe = net::MqttSubscribe(1, "a/b");
  const std::vector<uint8_t> expected_subscribe = {0x82, 0x08, 0x00, 0x01,
                                                   0x00, 0x03, 'a',  '/',  'b', 0x00};
  CHECK(subscribe == expected_subscribe);
  const std::vector<uint8_t> payload = {1, 2, 3};
  const auto publish = net::MqttPublish("a/b", payload, true);
  const std::vector<uint8_t> expected_publish = {0x31, 0x08, 0x00, 0x03,
                                                 'a',  '/',  'b',  1,    2,    3};
  CHECK(publish == expected_publish);
  CHECK(net::MqttPing() == std::vector<uint8_t>{0xC0, 0});
  CHECK(net::MqttDisconnect() == std::vector<uint8_t>{0xE0, 0});
}

REX_TEST_CASE("MQTT remaining length boundaries and short input", "[online_net]") {
  for (size_t length : {size_t(0), size_t(127), size_t(128), size_t(16383), size_t(16384)}) {
    std::vector<uint8_t> body(length, 0x55);
    auto packet = net::MqttPacket(0x30, body);
    net::MqttPacketView parsed;
    REQUIRE(net::MqttParse(packet.data(), packet.size(), &parsed) == int(packet.size()));
    CHECK(parsed.type == 3);
    CHECK(parsed.body_size == length);
    if (!packet.empty()) {
      CHECK(net::MqttParse(packet.data(), packet.size() - 1, &parsed) == 0);
    }
  }
}

REX_TEST_CASE("MQTT parser rejects overlong lengths and oversized packets", "[online_net]") {
  const std::vector<uint8_t> overlong = {0x30, 0x80, 0x80, 0x80, 0x80, 0x00};
  CHECK(net::MqttParse(overlong.data(), overlong.size(), nullptr) == -1);
  std::vector<uint8_t> oversized = {0x30};
  net::MqttLength(oversized, net::kMqttMaxPacketSize + 1);
  CHECK(net::MqttParse(oversized.data(), oversized.size(), nullptr) == -1);
}
