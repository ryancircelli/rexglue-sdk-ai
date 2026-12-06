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

REX_TEST_CASE("A port offset moves a lone copy's System Link ports out of the way",
              "[xam][system_link]") {
  // The value is read once per process; no other test calls SoloHostPort.
  setenv("REX_NET_SYSTEM_PORT_OFFSET", "60000", 1);
  CHECK(rex::xam::system_link::SoloHostPort(3074) == 60016);
  CHECK(rex::xam::system_link::SoloHostPort(1000) == 60008);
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
