/**
 * @file        hid/merge.cpp
 * @brief       Merging the pads of every driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "hid/input_internal.h"

namespace rex::hid {

namespace {

constexpr f64 kThumbstickMax = 32767.0;
constexpr f64 kThumbstickMaxSq = kThumbstickMax * kThumbstickMax;

}  // namespace

void ApplyRadialDeadzone(i16& axis_x, i16& axis_y, f64 deadzone) {
  if (!std::isfinite(deadzone) || deadzone <= 0.0) {
    return;
  }
  if (deadzone >= 1.0) {
    axis_x = 0;
    axis_y = 0;
    return;
  }
  const f64 x = static_cast<f64>(axis_x);
  const f64 y = static_cast<f64>(axis_y);
  const f64 r_sq = x * x + y * y;
  const f64 dz_radius = kThumbstickMax * deadzone;
  if (r_sq <= dz_radius * dz_radius) {
    axis_x = 0;
    axis_y = 0;
    return;
  }
  if (r_sq >= kThumbstickMaxSq) {
    return;
  }
  const f64 r = std::sqrt(r_sq);
  const f64 scale = std::clamp((r - dz_radius) / (r * (1.0 - deadzone)), 0.0, 1.0);
  axis_x = static_cast<i16>(std::lround(x * scale));
  axis_y = static_cast<i16>(std::lround(y * scale));
}

void ApplyStickDeadzones(PadState& state, f64 left_deadzone, f64 right_deadzone) {
  ApplyRadialDeadzone(state.thumb_lx, state.thumb_ly, left_deadzone);
  ApplyRadialDeadzone(state.thumb_rx, state.thumb_ry, right_deadzone);
}

namespace detail {

namespace {

i16 LargerMagnitude(i16 a, i16 b) {
  return std::abs(static_cast<int>(a)) >= std::abs(static_cast<int>(b)) ? a : b;
}

bool PastDeadzone(i16 axis) {
  return std::abs(static_cast<int>(axis)) >= kThumbDeadzone;
}

}  // namespace

void MergeInto(rex::hid::PadState& dst, const rex::hid::PadState& src) {
  dst.buttons = static_cast<u16>(dst.buttons | src.buttons);
  dst.left_trigger = std::max(dst.left_trigger, src.left_trigger);
  dst.right_trigger = std::max(dst.right_trigger, src.right_trigger);
  dst.thumb_lx = LargerMagnitude(dst.thumb_lx, src.thumb_lx);
  dst.thumb_ly = LargerMagnitude(dst.thumb_ly, src.thumb_ly);
  dst.thumb_rx = LargerMagnitude(dst.thumb_rx, src.thumb_rx);
  dst.thumb_ry = LargerMagnitude(dst.thumb_ry, src.thumb_ry);
}

bool IsNeutral(const rex::hid::PadState& state) {
  if (state.buttons != 0) {
    return false;
  }
  if (state.left_trigger >= kTriggerThreshold || state.right_trigger >= kTriggerThreshold) {
    return false;
  }
  return !PastDeadzone(state.thumb_lx) && !PastDeadzone(state.thumb_ly) &&
         !PastDeadzone(state.thumb_rx) && !PastDeadzone(state.thumb_ry);
}

void ApplyDeadzones(rex::hid::PadState& state, f64 left, f64 right) {
  ApplyStickDeadzones(state, left, right);
}

bool IsSamePad(const rex::hid::PadIdentity& a, const rex::hid::PadIdentity& b) {
  if (a.xinput_slot >= 0 && b.xinput_slot >= 0) {
    return a.xinput_slot == b.xinput_slot;
  }
  return !a.serial.empty() && !b.serial.empty() && a.vendor == b.vendor && a.product == b.product &&
         a.serial == b.serial;
}

void ActiveDeviceTracker::Observe(u32 user, const DeviceKey& key, const rex::hid::PadState& state) {
  if (user >= kMaxUsers || IsNeutral(state)) {
    return;
  }
  Entry& entry = entries_[user];
  if (entry.has.load(std::memory_order_acquire) &&
      entry.source.load(std::memory_order_relaxed) == key.source &&
      entry.id.load(std::memory_order_relaxed) == key.id.value) {
    return;
  }
  std::lock_guard lock(entry.write_mutex);
  const u64 seq = entry.seq.load(std::memory_order_relaxed);
  entry.seq.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  entry.source.store(key.source, std::memory_order_relaxed);
  entry.id.store(key.id.value, std::memory_order_relaxed);
  entry.has.store(true, std::memory_order_relaxed);
  entry.seq.store(seq + 2, std::memory_order_release);
}

bool ActiveDeviceTracker::GetActive(u32 user, DeviceKey& out) const {
  if (user >= kMaxUsers) {
    return false;
  }
  const Entry& entry = entries_[user];
  for (;;) {
    const u64 s1 = entry.seq.load(std::memory_order_acquire);
    if ((s1 & 1u) != 0) {
      continue;
    }
    const bool has = entry.has.load(std::memory_order_relaxed);
    const u32 source = entry.source.load(std::memory_order_relaxed);
    const u64 id = entry.id.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (entry.seq.load(std::memory_order_relaxed) == s1) {
      if (!has) {
        return false;
      }
      out = DeviceKey{source, rex::hid::PadDeviceID{id}};
      return true;
    }
  }
}

void ActiveDeviceTracker::Forget(const DeviceKey& key) {
  for (u32 user = 0; user < kMaxUsers; ++user) {
    Entry& entry = entries_[user];
    if (!entry.has.load(std::memory_order_acquire)) {
      continue;
    }
    std::lock_guard lock(entry.write_mutex);
    if (entry.has.load(std::memory_order_relaxed) &&
        entry.source.load(std::memory_order_relaxed) == key.source &&
        entry.id.load(std::memory_order_relaxed) == key.id.value) {
      const u64 seq = entry.seq.load(std::memory_order_relaxed);
      entry.seq.store(seq + 1, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release);
      entry.has.store(false, std::memory_order_relaxed);
      entry.seq.store(seq + 2, std::memory_order_release);
    }
  }
}

}  // namespace detail
}  // namespace rex::hid
