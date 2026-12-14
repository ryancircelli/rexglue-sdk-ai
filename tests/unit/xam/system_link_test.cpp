// SPDX-License-Identifier: 0BSD
// Address and port rules for System Link between copies on one host.
#include <cstdlib>

#include "rex_test.h"

#include "xam/system_link.h"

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
  CHECK_FALSE(sl::GuestEndpointOfHostPort(3077));
}

REX_TEST_CASE("UE3 discovery and game ports map into each copy's System Link block",
              "[xam][system_link]") {
  for (const uint16_t offset : {0, 30000, 41000}) {
    CHECK(sl::IsMappedPort(sl::kUE3DiscoveryPort));
    CHECK(sl::IsMappedPort(sl::kUE3GamePort));
    for (const uint32_t copy : {0u, 1u, 2u, 3u, 15u}) {
      const auto link = sl::HostPortAt(offset, copy, sl::kSystemLinkPort);
      const auto discovery = sl::HostPortAt(offset, copy, sl::kUE3DiscoveryPort);
      const auto game = sl::HostPortAt(offset, copy, sl::kUE3GamePort);
      CHECK(discovery != game);
      CHECK(discovery != link);
      CHECK(game != link);
      CHECK(discovery != sl::HostPortAt(offset, (copy + 1) % 16, sl::kUE3DiscoveryPort));
      CHECK(game != sl::HostPortAt(offset, (copy + 1) % 16, sl::kUE3GamePort));
      const auto discovery_source = sl::GuestEndpointAt(offset, discovery);
      const auto game_source = sl::GuestEndpointAt(offset, game);
      REQUIRE(discovery_source);
      REQUIRE(game_source);
      CHECK(discovery_source->instance == copy);
      CHECK(discovery_source->port == sl::kUE3DiscoveryPort);
      CHECK(game_source->instance == copy);
      CHECK(game_source->port == sl::kUE3GamePort);
    }
  }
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

REX_TEST_CASE("A port offset moves a lone copy's System Link ports out of the way",
              "[xam][system_link]") {
  // The value is read once per process; no other test calls SoloHostPort.
  setenv("REX_NET_SYSTEM_PORT_OFFSET", "60000", 1);
  CHECK(rex::xam::system_link::SoloHostPort(3074) == 60016);
  CHECK(rex::xam::system_link::SoloHostPort(1000) == 60008);
  CHECK(rex::xam::system_link::SoloHostPort(1001) == 60009);
  CHECK(rex::xam::system_link::SoloHostPort(7777) == 7777);   // solo offset moves 3074 and <1024 only
  CHECK(rex::xam::system_link::SoloHostPort(14001) == 14001);
  CHECK(rex::xam::system_link::SoloHostPort(5000) == 5000);  // not a mapped port
  CHECK(rex::xam::system_link::SoloHostPort(0) == 0);        // any port stays any port
  unsetenv("REX_NET_SYSTEM_PORT_OFFSET");
}

REX_TEST_CASE("A copy's title address has a stand-in that maps back", "[xam][system_link]") {
  CHECK(sl::StandInAddress(0x7F000102u) == 0x00000102u);
  CHECK(sl::PeerAddress(0x00000102u) == 0x7F000102u);
  CHECK(sl::PeerAddress(sl::StandInAddress(sl::InstanceAddress(15))) == sl::InstanceAddress(15));
  // Not a copy: unchanged both ways.
  CHECK(sl::StandInAddress(0xC0A80105u) == 0xC0A80105u);
  CHECK(sl::StandInAddress(0x7F000001u) == 0x7F000001u);
  CHECK(sl::PeerAddress(0x00000001u) == 0x00000001u);
  CHECK(sl::PeerAddress(0x00000111u) == 0x00000111u);
  CHECK(sl::PeerAddress(0xC0A80105u) == 0xC0A80105u);
}

REX_TEST_CASE("A port offset moves every copy's port block, so two copy groups never share ports",
              "[xam][system_link]") {
  CHECK(sl::HostPortAt(0, 1, 3074) == sl::HostPort(1, 3074));  // no offset: the fixed blocks
  CHECK(sl::HostPortAt(41000, 0, 3074) == 41000);
  CHECK(sl::HostPortAt(41000, 1, 3074) == 41016);
  CHECK(sl::HostPortAt(41000, 1, 1000) == 41000 + 256 + 16 + 1000 % 16);
  CHECK(sl::AnyPortHostPortAt(0, 1, 1023) == sl::kPrivilegedPortBase + 16 + 1023 % 16);
  CHECK(sl::AnyPortHostPortAt(41000, 1, 1023) == 41000 + 256 + 16 + 1023 % 16);
  CHECK(sl::HostPortAt(41000, 1, 5000) == 5000);  // not a mapped port
  auto link = sl::GuestEndpointAt(41000, 41016);
  REQUIRE(link);
  CHECK(link->instance == 1);
  CHECK(link->port == 3074);
  auto privileged = sl::GuestEndpointAt(41000, uint16_t(41000 + 256 + 16 + 1000 % 16));
  REQUIRE(privileged);
  CHECK(privileged->instance == 1);
  CHECK_FALSE(sl::GuestEndpointAt(41000, 3074 + 16));  // the fixed block is not ours with an offset
}
