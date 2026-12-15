// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/touch_input.cpp
 * @brief       Platform-neutral virtual touch gamepad bridge implementation.
 */

#include <rex/hid/touch_input.h>

#include "hid/touch_normalize.h"

namespace rex::hid {

PadState NormalizeTouchState(const TouchPadState& touch) {
  return detail::NormalizeTouchControls(touch.buttons, touch.left_trigger, touch.right_trigger,
                                        touch.left_stick_x, touch.left_stick_y, touch.right_stick_x,
                                        touch.right_stick_y);
}

PadState MergeTouchWithPad(const PadState& physical, const TouchPadState& touch) {
  return detail::MergePadStates(physical, NormalizeTouchState(touch));
}

TouchInputBridge& TouchInputBridge::Global() {
  static TouchInputBridge instance(true);
  return instance;
}

TouchInputBridge::TouchInputBridge() : TouchInputBridge(false) {}

TouchInputBridge::TouchInputBridge(bool use_global_store)
    : use_global_store_(use_global_store) {}

void TouchInputBridge::PublishTouchStateLocked(const TouchPadState& state) noexcept {
  const u64 seq = seq_.load(std::memory_order_relaxed);
  seq_.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  state_buttons_.store(state.buttons, std::memory_order_relaxed);
  state_lt_.store(state.left_trigger, std::memory_order_relaxed);
  state_rt_.store(state.right_trigger, std::memory_order_relaxed);
  state_lx_.store(state.left_stick_x, std::memory_order_relaxed);
  state_ly_.store(state.left_stick_y, std::memory_order_relaxed);
  state_rx_.store(state.right_stick_x, std::memory_order_relaxed);
  state_ry_.store(state.right_stick_y, std::memory_order_relaxed);
  seq_.store(seq + 2, std::memory_order_release);
}

void TouchInputBridge::SetConnected(bool connected) {
  if (use_global_store_) {
    rex_touch_input_set_connected(connected ? 1u : 0u);
    return;
  }
  const bool previous = connected_.exchange(connected, std::memory_order_acq_rel);
  if (previous != connected) {
    if (!connected) {
      Reset();
    }
    revision_.fetch_add(1, std::memory_order_acq_rel);
  }
}

bool TouchInputBridge::IsConnected() const {
  if (use_global_store_) {
    return rex_touch_input_read(nullptr) != 0;
  }
  return connected_.load(std::memory_order_acquire);
}

void TouchInputBridge::UpdateState(const TouchPadState& state) {
  if (use_global_store_) {
    const uint8_t active = rex_touch_input_read(nullptr);
    rex_touch_input_set(state.left_stick_x, state.left_stick_y, state.right_stick_x,
                        state.right_stick_y, state.left_trigger, state.right_trigger, state.buttons,
                        active);
    return;
  }
  std::lock_guard lock(write_mutex_);
  writer_state_ = state;
  PublishTouchStateLocked(writer_state_);
}

void TouchInputBridge::SetButtons(u16 buttons) {
  if (use_global_store_) {
    TouchPadState state = GetTouchState();
    state.buttons = buttons;
    rex_touch_input_set(state.left_stick_x, state.left_stick_y, state.right_stick_x,
                        state.right_stick_y, state.left_trigger, state.right_trigger, state.buttons,
                        1u);
    return;
  }
  std::lock_guard lock(write_mutex_);
  writer_state_.buttons = buttons;
  PublishTouchStateLocked(writer_state_);
}

void TouchInputBridge::SetTriggers(f32 left_trigger, f32 right_trigger) {
  if (use_global_store_) {
    TouchPadState state = GetTouchState();
    state.left_trigger = left_trigger;
    state.right_trigger = right_trigger;
    rex_touch_input_set(state.left_stick_x, state.left_stick_y, state.right_stick_x,
                        state.right_stick_y, state.left_trigger, state.right_trigger, state.buttons,
                        1u);
    return;
  }
  std::lock_guard lock(write_mutex_);
  writer_state_.left_trigger = left_trigger;
  writer_state_.right_trigger = right_trigger;
  PublishTouchStateLocked(writer_state_);
}

void TouchInputBridge::SetSticks(f32 left_x, f32 left_y, f32 right_x, f32 right_y) {
  if (use_global_store_) {
    TouchPadState state = GetTouchState();
    state.left_stick_x = left_x;
    state.left_stick_y = left_y;
    state.right_stick_x = right_x;
    state.right_stick_y = right_y;
    rex_touch_input_set(state.left_stick_x, state.left_stick_y, state.right_stick_x,
                        state.right_stick_y, state.left_trigger, state.right_trigger, state.buttons,
                        1u);
    return;
  }
  std::lock_guard lock(write_mutex_);
  writer_state_.left_stick_x = left_x;
  writer_state_.left_stick_y = left_y;
  writer_state_.right_stick_x = right_x;
  writer_state_.right_stick_y = right_y;
  PublishTouchStateLocked(writer_state_);
}

void TouchInputBridge::Reset() {
  if (use_global_store_) {
    const uint8_t was_active = rex_touch_input_read(nullptr);
    rex_touch_input_clear();
    if (was_active) {
      rex_touch_input_set_connected(1u);
    }
    return;
  }
  {
    std::lock_guard lock(write_mutex_);
    writer_state_ = {};
    PublishTouchStateLocked(writer_state_);
  }
  vibration_packed_.store(0u, std::memory_order_release);
}

TouchPadState TouchInputBridge::GetTouchState() const {
  if (use_global_store_) {
    RexTouchInputSnapshot snap{};
    rex_touch_input_read(&snap);
    TouchPadState state{};
    state.buttons = snap.buttons;
    state.left_trigger = snap.left_trigger;
    state.right_trigger = snap.right_trigger;
    state.left_stick_x = snap.left_stick_x;
    state.left_stick_y = snap.left_stick_y;
    state.right_stick_x = snap.right_stick_x;
    state.right_stick_y = snap.right_stick_y;
    return state;
  }
  TouchPadState state{};
  for (;;) {
    const u64 s1 = seq_.load(std::memory_order_acquire);
    if ((s1 & 1u) != 0) {
      continue;
    }
    state.buttons = state_buttons_.load(std::memory_order_relaxed);
    state.left_trigger = state_lt_.load(std::memory_order_relaxed);
    state.right_trigger = state_rt_.load(std::memory_order_relaxed);
    state.left_stick_x = state_lx_.load(std::memory_order_relaxed);
    state.left_stick_y = state_ly_.load(std::memory_order_relaxed);
    state.right_stick_x = state_rx_.load(std::memory_order_relaxed);
    state.right_stick_y = state_ry_.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (seq_.load(std::memory_order_relaxed) == s1) {
      return state;
    }
  }
}

PadState TouchInputBridge::GetPadState() const {
  return NormalizeTouchState(GetTouchState());
}

PadState TouchInputBridge::MergeWith(const PadState& physical) const {
  if (!IsConnected()) {
    return physical;
  }
  return MergeTouchWithPad(physical, GetTouchState());
}

PadVibration TouchInputBridge::GetVibration() const {
  if (use_global_store_) {
    PadVibration vib{};
    rex_touch_input_get_vibration(&vib.left_motor, &vib.right_motor);
    return vib;
  }
  const u32 packed = vibration_packed_.load(std::memory_order_acquire);
  return PadVibration{static_cast<u16>(packed >> 16), static_cast<u16>(packed & 0xFFFFu)};
}

std::string_view TouchInputBridge::GetName() const {
  return "touch";
}

Result<void> TouchInputBridge::Initialize(IDriverContext& context) {
  (void)context;
  return Ok();
}

void TouchInputBridge::Shutdown() {
  SetConnected(false);
}

u64 TouchInputBridge::GetDeviceRevision() const {
  if (use_global_store_) {
    return rex_touch_input_revision();
  }
  return revision_.load(std::memory_order_acquire);
}

void TouchInputBridge::EnumerateDevices(std::vector<PadDevice>& out) {
  out.clear();
  if (!IsConnected()) {
    return;
  }
  PadDevice device{};
  device.id = kVirtualDeviceID;
  device.name = "Virtual Touch Controller";
  device.info.type = PadType::kX360;
  device.identity.path = "touch://virtual-0";
  device.identity.local = true;
  out.push_back(std::move(device));
}

Result<PadState> TouchInputBridge::GetDeviceState(PadDeviceID id) {
  if (!IsConnected() || id != kVirtualDeviceID) {
    return Err<PadState>(ErrorCategory::kNotFound, "virtual touch pad is not connected");
  }
  return GetPadState();
}

Result<PadCapabilities> TouchInputBridge::GetDeviceCapabilities(PadDeviceID id) {
  if (!IsConnected() || id != kVirtualDeviceID) {
    return Err<PadCapabilities>(ErrorCategory::kNotFound, "virtual touch pad is not connected");
  }
  PadCapabilities caps{};
  caps.subtype = 0x01;
  caps.supported.buttons = static_cast<u16>(
      kPadDPadUp | kPadDPadDown | kPadDPadLeft | kPadDPadRight | kPadStart | kPadBack |
      kPadLeftThumb | kPadRightThumb | kPadLeftShoulder | kPadRightShoulder | kPadGuide | kPadA |
      kPadB | kPadX | kPadY);
  caps.supported.left_trigger = 0xFF;
  caps.supported.right_trigger = 0xFF;
  caps.supported.thumb_lx = 32767;
  caps.supported.thumb_ly = 32767;
  caps.supported.thumb_rx = 32767;
  caps.supported.thumb_ry = 32767;
  caps.motors.left_motor = 0xFFFF;
  caps.motors.right_motor = 0xFFFF;
  return caps;
}

Result<void> TouchInputBridge::SetDeviceVibration(PadDeviceID id, const PadVibration& vibration) {
  if (!IsConnected() || id != kVirtualDeviceID) {
    return Err<void>(ErrorCategory::kNotFound, "virtual touch pad is not connected");
  }
  if (use_global_store_) {
    rex_touch_input_set_vibration(vibration.left_motor, vibration.right_motor);
    return Ok();
  }
  const u32 packed = (static_cast<u32>(vibration.left_motor) << 16) | vibration.right_motor;
  vibration_packed_.store(packed, std::memory_order_release);
  return Ok();
}

}  // namespace rex::hid
