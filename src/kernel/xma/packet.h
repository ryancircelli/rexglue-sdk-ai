/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <stdint.h>

#include <rex/types.h>

namespace rex::kernel::xma {

static constexpr u32 kMaxFrameLength = 0x7FFF;

/**
 * Counts the frames that begin in a packet. Valid only for XMA2 packets.
 */
inline u8 GetPacketFrameCount(const u8* packet) {
  return packet[0] >> 2;
}

/**
 * Locates the first frame in a packet.
 *
 * @return The offset in bits.
 */
inline u32 GetPacketFrameOffset(const u8* packet) {
  u32 val = static_cast<u16>(((packet[0] & 0x3) << 13) | (packet[1] << 5) | (packet[2] >> 3));
  return val + 32;
}

inline u8 GetPacketMetadata(const u8* packet) {
  return packet[2] & 0x7;
}

inline bool IsPacketXMA2Type(const u8* packet) {
  return GetPacketMetadata(packet) == 1;
}

inline u8 GetPacketSkipCount(const u8* packet) {
  return packet[3];
}

// Index of the next packet of the same stream after `packet` (at `index`): a buffer may
// interleave several streams, so follow the skip count instead of index + 1 (xenia-canary
// 7015473a7, BSD-3; LEGO games froze). Skip 0xFF ends the stream in this buffer (returns count).
inline u32 NextStreamPacket(const u8* packet, u32 index, u32 count) {
  const u8 skip = GetPacketSkipCount(packet);
  return skip == 0xFF ? count : index + skip + 1;
}

}  // namespace rex::kernel::xma
