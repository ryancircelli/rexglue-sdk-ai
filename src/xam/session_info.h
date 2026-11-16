// SPDX-License-Identifier: 0BSD
// XSESSION_INFO for a hosted session: session id (XNKID), host address (XNADDR), key (XNKEY).
#pragma once

#include <cstddef>
#include <cstdint>
#include <random>

#include <rex/platform.h>

namespace rex::xam {

constexpr size_t kXnAddrSize = 0x24;
constexpr size_t kXnKidSize = 8;
constexpr size_t kXnKeySize = 16;
constexpr size_t kSessionInfoSize = kXnKidSize + kXnAddrSize + kXnKeySize;  // 0x3C

// The XNADDR (big-endian guest layout) NetDll_XNetGetTitleXnAddr reports for this console now.
REX_XAM_API void GetTitleXnAddrBytes(uint8_t out[kXnAddrSize]);

// Writes a host XSESSION_INFO to `info` (kSessionInfoSize bytes): a random system-link session id
// (top byte 0, never all zero), `host_xnaddr` and a random key.
REX_XAM_API void FillHostSessionInfo(uint8_t* info, const uint8_t host_xnaddr[kXnAddrSize],
                                     std::mt19937_64& rng);

// A random 64-bit session nonce.
REX_XAM_API uint64_t NewSessionNonce(std::mt19937_64& rng);

// Process-wide generator, seeded from the OS.
REX_XAM_API std::mt19937_64& SessionRng();

}  // namespace rex::xam
