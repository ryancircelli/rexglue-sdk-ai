// SPDX-License-Identifier: 0BSD
#include "rex_test.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

#include <rex/xam/online_relay.h>
#include "xam/system_link.h"
#include "xam/socket_object.h"
#include "xam/system_link_socket.h"

#if !REX_PLATFORM_WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace sl = rex::xam::system_link;
namespace online = rex::xam::online;

REX_TEST_CASE("Relay datagram classification is conservative", "[online_relay]") {
  uint8_t punch[18] = {};
  std::memcpy(punch, "BO2ZMPCH", 8);
  CHECK(online::Classify(31000, 0, 0, punch, sizeof(punch)) == online::Datagram::kPunch);
  uint8_t stun[20] = {};
  stun[0] = 0x01;
  stun[1] = 0x01;
  stun[4] = 0x21;
  stun[5] = 0x12;
  stun[6] = 0xA4;
  stun[7] = 0x42;
  CHECK(online::Classify(31000, 0, 0, stun, sizeof(stun)) == online::Datagram::kStun);
  stun[1] = 0x11;
  CHECK(online::Classify(31000, 0, 0, stun, sizeof(stun)) == online::Datagram::kStun);
  uint8_t title[] = {0xFF, 0xFF, 0xFF, 0xFF};
  CHECK(online::Classify(31000, 0, 0, title, sizeof(title)) == online::Datagram::kTitle);
  CHECK(online::Classify(31000, 0, 0, punch, 17) == online::Datagram::kTitle);
}

REX_TEST_CASE("Default internet System Link ports round trip", "[online_relay]") {
  if (!sl::LocalInstance()) {
    CHECK(sl::HostPort(1000) == 31000);
    CHECK(sl::HostPort(1002) == 31002);
    CHECK(sl::GuestPort(31002) == 1002);
  }
}

REX_TEST_CASE("XNADDR tags match the original-build fixture", "[online_relay]") {
  sl::ForgetInternetPeers();
  sl::NameConsoleLan(0xC0000201u, 0x1122334455667788ull, 0xC0A8011Du);
  std::array<uint8_t, 36> address{};
  sl::MakeTitleXnAddr(0xC0000201u, address.data());
  const std::array<uint8_t, 36> expected = {
      0xC0, 0x00, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x42,
      0xC0, 0x00, 0x02, 0x01, 0x42, 0x5A, 0x01, 0x00, 0x11, 0x22, 0x33, 0x44,
      0x55, 0x66, 0x77, 0x88, 0xC0, 0xA8, 0x01, 0x1D, 0x00, 0x00, 0x00, 0x00};
  CHECK(address == expected);
  CHECK(sl::XnAddrToTitleIp(address.data()) == 0xC0000201u);
  sl::ForgetInternetPeers();
}

#if !REX_PLATFORM_WIN32
REX_TEST_CASE("Side socket references share one UDP endpoint", "[online_relay]") {
  const int receiver = socket(AF_INET, SOCK_DGRAM, 0);
  REQUIRE(receiver >= 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(0x7F000001);
  REQUIRE(bind(receiver, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  socklen_t address_size = sizeof(address);
  REQUIRE(getsockname(receiver, reinterpret_cast<sockaddr*>(&address), &address_size) == 0);
  bool bound = false;
  const int64_t first = sl::OpenSideSocket(0, &bound);
  REQUIRE(first >= 0);
  CHECK(bound);
  const int64_t second = sl::OpenSideSocket(0, &bound);
  CHECK(second == first);
  sl::CloseSideSocket(first);
  const char payload[] = "side";
  CHECK(sl::SideSend(second, 0x7F000001, ntohs(address.sin_port), payload, 4) == 4);
  char received[8] = {};
  int count = -1;
  for (int i = 0; i < 50 && count < 0; ++i) {
    count = int(recv(receiver, received, sizeof(received), MSG_DONTWAIT));
    if (count < 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  REQUIRE(count == 4);
  CHECK(std::memcmp(received, payload, 4) == 0);
  sl::CloseSideSocket(second);
  close(receiver);
}
#endif
