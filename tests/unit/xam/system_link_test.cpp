// SPDX-License-Identifier: 0BSD
// Address and port rules for System Link between copies on one host.
#include "rex_test.h"

#include <cstdio>
#include <cstring>
#include <string>

#include "xam/system_link.h"
#include "xam/system_link_socket.h"

namespace sl = rex::xam::system_link;

REX_TEST_CASE("REX_INSTANCE accepts 0 to 15 only", "[xam][system_link]") {
  CHECK(sl::ParseInstance("0") == 0u);
  CHECK(sl::ParseInstance("15") == 15u);
  CHECK_FALSE(sl::ParseInstance("16"));
  CHECK_FALSE(sl::ParseInstance("-1"));
  CHECK_FALSE(sl::ParseInstance("1a"));
  CHECK_FALSE(sl::ParseInstance(""));
  CHECK_FALSE(sl::ParseInstance(nullptr));
}

REX_TEST_CASE("Each copy has its own title address", "[xam][system_link]") {
  CHECK(sl::InstanceAddress(0) == 0x7F000101u);
  CHECK(sl::InstanceAddress(3) == 0x7F000104u);
  CHECK(sl::InstanceOfAddress(0x7F000104u) == 3u);
  CHECK_FALSE(sl::InstanceOfAddress(0x7F000001u));
  CHECK_FALSE(sl::InstanceOfAddress(0x7F000111u));
}

REX_TEST_CASE("Port 3074 maps to a port per copy and back", "[xam][system_link]") {
  CHECK(sl::HostPort(0, 3074) == 3074);
  CHECK(sl::HostPort(2, 3074) == 3106);
  auto source = sl::GuestEndpointOfHostPort(3106);
  REQUIRE(source);
  CHECK(source->instance == 2u);
  CHECK(source->port == 3074);
  CHECK_FALSE(sl::GuestEndpointOfHostPort(3075));
}

REX_TEST_CASE("Privileged ports map into a block per copy and back", "[xam][system_link]") {
  const uint16_t host = sl::HostPort(1, 1000);
  CHECK(host > 1024);
  CHECK(host != sl::HostPort(0, 1000));
  CHECK(host != sl::HostPort(2, 1000));
  auto source = sl::GuestEndpointOfHostPort(host);
  REQUIRE(source);
  CHECK(source->instance == 1u);
  CHECK(source->port == 1000);
}

REX_TEST_CASE("Other ports are not mapped", "[xam][system_link]") {
  CHECK(sl::HostPort(5, 0) == 0);
  CHECK(sl::HostPort(5, 5000) == 5000);
  CHECK_FALSE(sl::IsMappedPort(1024));
  CHECK_FALSE(sl::GuestEndpointOfHostPort(50000));
}

REX_TEST_CASE("Broadcast addresses", "[xam][system_link]") {
  CHECK(sl::IsBroadcastAddress(0xFFFFFFFFu));
  CHECK(sl::IsBroadcastAddress(0xC0A801FFu));
  CHECK_FALSE(sl::IsBroadcastAddress(0x7F000101u));
}

REX_TEST_CASE("Tagged XNADDR matches the original-build golden fixture", "[xam][system_link]") {
  namespace sl = rex::xam::system_link;
  // Golden: ina 192.0.2.1, relay session 0x1122334455667788, LAN 192.168.1.29.
  sl::ForgetInternetPeers();
  sl::NameConsoleLan(0xC0000201u, 0x1122334455667788ull, 0xC0A8011Du);
  uint8_t out[36];
  sl::MakeTitleXnAddr(0xC0000201u, out);
  std::string hex;
  for (uint8_t b : out) {
    char buf[3];
    std::snprintf(buf, sizeof(buf), "%02x", b);
    hex += buf;
  }
  CHECK(hex == "c00002010000000000000242c0000201425a01001122334455667788c0a8011d00000000");
  CHECK(sl::XnAddrToTitleIp(out) == 0xC0000201u);
  sl::ForgetInternetPeers();
}
