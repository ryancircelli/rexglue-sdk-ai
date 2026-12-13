// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/touch_input.cpp
 * @brief       Platform-neutral virtual touch gamepad bridge implementation.
 */

#include <rex/hid/touch_input.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace rex::hid {

namespace {

u8 NormalizeTrigger(f32 value) {
  if (!std::isfinite(value)) {
    return 0;
  }
  const f32 clamped = std::clamp(value, 0.0f, 1.0f);
  return static_cast<u8>(std::lround(clamped * 255.0f));
}

i16 NormalizeAxis(f32 value) {
  if (!std::isfinite(value)) {
    return 0;
  }
  const f32 clamped = std::clamp(value, -1.0f, 1.0f);
  const long scaled =
      clamped >= 0.0f ? std::lround(clamped * 32767.0f) : std::lround(clamped * 32768.0f);
  return static_cast<i16>(std::clamp(scaled, -32768L, 32767L));
}

i16 LargerMagnitude(i16 a, i16 b) {
  return std::abs(static_cast<int>(a)) >= std::abs(static_cast<int>(b)) ? a : b;
}

}  // namespace

PadState NormalizeTouchState(const TouchPadState& touch) {
  PadState out{};
  out.buttons = touch.buttons;
  out.left_trigger = NormalizeTrigger(touch.left_trigger);
  out.right_trigger = NormalizeTrigger(touch.right_trigger);
  out.thumb_lx = NormalizeAxis(touch.left_stick_x);
  out.thumb_ly = NormalizeAxis(touch.left_stick_y);
  out.thumb_rx = NormalizeAxis(touch.right_stick_x);
  out.thumb_ry = NormalizeAxis(touch.right_stick_y);
  return out;
}

PadState MergeTouchWithPad(const PadState& physical, const TouchPadState& touch) {
  const PadState virtual_pad = NormalizeTouchState(touch);
  PadState merged{};
  merged.buttons = static_cast<u16>(physical.buttons | virtual_pad.buttons);
  merged.left_trigger = std::max(physical.left_trigger, virtual_pad.left_trigger);
  merged.right_trigger = std::max(physical.right_trigger, virtual_pad.right_trigger);
  merged.thumb_lx = LargerMagnitude(physical.thumb_lx, virtual_pad.thumb_lx);
  merged.thumb_ly = LargerMagnitude(physical.thumb_ly, virtual_pad.thumb_ly);
  merged.thumb_rx = LargerMagnitude(physical.thumb_rx, virtual_pad.thumb_rx);
  merged.thumb_ry = LargerMagnitude(physical.thumb_ry, virtual_pad.thumb_ry);
  return merged;
}

TouchInputBridge& TouchInputBridge::Global() {
  static TouchInputBridge instance(true);
  return instance;
}

TouchInputBridge::TouchInputBridge() : TouchInputBridge(false) {}

TouchInputBridge::TouchInputBridge(bool use_global_store)
    : use_global_store_(use_global_store) {}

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
  std::lock_guard lock(mutex_);
  touch_state_ = state;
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
  std::lock_guard lock(mutex_);
  touch_state_.buttons = buttons;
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
  std::lock_guard lock(mutex_);
  touch_state_.left_trigger = left_trigger;
  touch_state_.right_trigger = right_trigger;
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
  std::lock_guard lock(mutex_);
  touch_state_.left_stick_x = left_x;
  touch_state_.left_stick_y = left_y;
  touch_state_.right_stick_x = right_x;
  touch_state_.right_stick_y = right_y;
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
  std::lock_guard lock(mutex_);
  touch_state_ = {};
  vibration_ = {};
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
  std::lock_guard lock(mutex_);
  return touch_state_;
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
  std::lock_guard lock(mutex_);
  return vibration_;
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
  std::lock_guard lock(mutex_);
  vibration_ = vibration;
  return Ok();
}

}  // namespace rex::hid
