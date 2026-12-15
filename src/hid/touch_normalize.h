// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/touch_normalize.h
 * @brief       Shared inline normalization and merge helpers for virtual touch gamepad inputs.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include <rex/hid/pad.h>
#include <rex/types.h>

namespace rex::hid::detail {

inline u8 NormalizeTouchTrigger(f32 value) noexcept {
  if (!std::isfinite(value)) {
    return 0;
  }
  const f32 clamped = std::clamp(value, 0.0f, 1.0f);
  return static_cast<u8>(std::lround(clamped * 255.0f));
}

inline i16 NormalizeTouchAxis(f32 value) noexcept {
  if (!std::isfinite(value)) {
    return 0;
  }
  const f32 clamped = std::clamp(value, -1.0f, 1.0f);
  const long scaled =
      clamped >= 0.0f ? std::lround(clamped * 32767.0f) : std::lround(clamped * 32768.0f);
  return static_cast<i16>(std::clamp(scaled, -32768L, 32767L));
}

inline i16 LargerAxisMagnitude(i16 a, i16 b) noexcept {
  return std::abs(static_cast<int>(a)) >= std::abs(static_cast<int>(b)) ? a : b;
}

inline PadState NormalizeTouchControls(u16 buttons, f32 left_trigger, f32 right_trigger,
                                       f32 left_stick_x, f32 left_stick_y, f32 right_stick_x,
                                       f32 right_stick_y) noexcept {
  PadState out{};
  out.buttons = buttons;
  out.left_trigger = NormalizeTouchTrigger(left_trigger);
  out.right_trigger = NormalizeTouchTrigger(right_trigger);
  out.thumb_lx = NormalizeTouchAxis(left_stick_x);
  out.thumb_ly = NormalizeTouchAxis(left_stick_y);
  out.thumb_rx = NormalizeTouchAxis(right_stick_x);
  out.thumb_ry = NormalizeTouchAxis(right_stick_y);
  return out;
}

inline PadState MergePadStates(const PadState& physical, const PadState& virtual_pad) noexcept {
  PadState merged{};
  merged.buttons = static_cast<u16>(physical.buttons | virtual_pad.buttons);
  merged.left_trigger = std::max(physical.left_trigger, virtual_pad.left_trigger);
  merged.right_trigger = std::max(physical.right_trigger, virtual_pad.right_trigger);
  merged.thumb_lx = LargerAxisMagnitude(physical.thumb_lx, virtual_pad.thumb_lx);
  merged.thumb_ly = LargerAxisMagnitude(physical.thumb_ly, virtual_pad.thumb_ly);
  merged.thumb_rx = LargerAxisMagnitude(physical.thumb_rx, virtual_pad.thumb_rx);
  merged.thumb_ry = LargerAxisMagnitude(physical.thumb_ry, virtual_pad.thumb_ry);
  return merged;
}

}  // namespace rex::hid::detail
