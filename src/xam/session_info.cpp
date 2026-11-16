// SPDX-License-Identifier: 0BSD
// Host session info for XGISessionCreate.
#include "xam/session_info.h"

#include <algorithm>
#include <cstring>

namespace rex::xam {

void FillHostSessionInfo(uint8_t* info, const uint8_t host_xnaddr[kXnAddrSize],
                         std::mt19937_64& rng) {
  uint8_t id[kXnKidSize];
  do {
    for (auto& b : id) b = uint8_t(rng());
    id[0] = 0;  // top byte 0 marks a system-link session id
  } while (std::all_of(id, id + kXnKidSize, [](uint8_t b) { return b == 0; }));
  std::memcpy(info, id, kXnKidSize);
  std::memcpy(info + kXnKidSize, host_xnaddr, kXnAddrSize);
  for (size_t i = 0; i < kXnKeySize; ++i) {
    info[kXnKidSize + kXnAddrSize + i] = uint8_t(rng());
  }
}

uint64_t NewSessionNonce(std::mt19937_64& rng) {
  return rng();
}

std::mt19937_64& SessionRng() {
  static std::mt19937_64 rng{std::random_device{}()};
  return rng;
}

}  // namespace rex::xam
