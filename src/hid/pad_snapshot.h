// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/pad_snapshot.h
 * @brief       Compact bit-packing helpers for lock-free PadState snapshots.
 */

#pragma once

#include <rex/hid/pad.h>
#include <rex/types.h>

namespace rex::hid::detail {

inline u64 PackPadLo(const PadState& state) noexcept {
  return static_cast<u64>(state.buttons) |
         (static_cast<u64>(state.left_trigger) << 16) |
         (static_cast<u64>(state.right_trigger) << 24) |
         (static_cast<u64>(static_cast<u16>(state.thumb_lx)) << 32) |
         (static_cast<u64>(static_cast<u16>(state.thumb_ly)) << 48);
}

inline u32 PackPadHi(const PadState& state) noexcept {
  return static_cast<u32>(static_cast<u16>(state.thumb_rx)) |
         (static_cast<u32>(static_cast<u16>(state.thumb_ry)) << 16);
}

inline PadState UnpackPad(u64 lo, u32 hi) noexcept {
  PadState state{};
  state.buttons = static_cast<u16>(lo & 0xFFFFu);
  state.left_trigger = static_cast<u8>((lo >> 16) & 0xFFu);
  state.right_trigger = static_cast<u8>((lo >> 24) & 0xFFu);
  state.thumb_lx = static_cast<i16>(static_cast<u16>((lo >> 32) & 0xFFFFu));
  state.thumb_ly = static_cast<i16>(static_cast<u16>((lo >> 48) & 0xFFFFu));
  state.thumb_rx = static_cast<i16>(static_cast<u16>(hi & 0xFFFFu));
  state.thumb_ry = static_cast<i16>(static_cast<u16>((hi >> 16) & 0xFFFFu));
  return state;
}

}  // namespace rex::hid::detail
