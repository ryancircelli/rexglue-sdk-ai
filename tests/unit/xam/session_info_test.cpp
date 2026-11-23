// SPDX-License-Identifier: 0BSD
// Host session info: system-link id, title address and key.
#include "rex_test.h"

#include <cstring>

#include "xam/session_info.h"
#include "xam/system_link.h"

using namespace rex::xam;

REX_TEST_CASE("Host session info has a system-link id, the host address and a key",
              "[xam][session_info]") {
  uint8_t host[kXnAddrSize];
  GetTitleXnAddrBytes(host);
  std::mt19937_64 rng(1);
  for (int i = 0; i < 64; ++i) {
    uint8_t info[kSessionInfoSize];
    std::memset(info, 0xAA, sizeof(info));
    FillHostSessionInfo(info, host, rng);
    CHECK(info[0] == 0);
    bool nonzero = false;
    for (size_t b = 0; b < kXnKidSize; ++b) nonzero |= info[b] != 0;
    CHECK(nonzero);
    CHECK(std::memcmp(info + kXnKidSize, host, kXnAddrSize) == 0);
  }
}

REX_TEST_CASE("Title address carries the System Link identity", "[xam][session_info]") {
  uint8_t host[kXnAddrSize];
  GetTitleXnAddrBytes(host);
  uint32_t lan = 0;
  const uint8_t loopback[4] = {127, 0, 0, 1};
  if (rex::xam::system_link::LanAddress(&lan, nullptr)) {
    const uint8_t expected[4] = {uint8_t(lan >> 24), uint8_t(lan >> 16), uint8_t(lan >> 8),
                                 uint8_t(lan)};
    CHECK(std::memcmp(host, expected, 4) == 0);
    CHECK(std::memcmp(host + 12, expected, 4) == 0);
  } else {
    CHECK(std::memcmp(host, loopback, 4) == 0);
  }
  CHECK(host[10] == 0x02);
  CHECK(host[11] == 0x42);
}

REX_TEST_CASE("Session ids and keys differ between creates", "[xam][session_info]") {
  uint8_t host[kXnAddrSize] = {};
  std::mt19937_64 rng(7);
  uint8_t a[kSessionInfoSize], b[kSessionInfoSize];
  FillHostSessionInfo(a, host, rng);
  FillHostSessionInfo(b, host, rng);
  CHECK(std::memcmp(a, b, kXnKidSize) != 0);
  CHECK(std::memcmp(a + 0x2C, b + 0x2C, kXnKeySize) != 0);
  CHECK(NewSessionNonce(rng) != NewSessionNonce(rng));
}
