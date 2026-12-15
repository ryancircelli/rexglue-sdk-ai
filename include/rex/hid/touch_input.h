// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/touch_input.h
 * @brief       Platform-neutral virtual touch gamepad bridge for mobile (iOS/UIKit/SwiftUI) hosts.
 */

#pragma once

#include <atomic>
#include <mutex>
#include <string_view>
#include <vector>

#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/hid/touch_input_c.h>
#include <rex/platform.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::hid {

/**
 * Normalized virtual gamepad state pushed from a touch overlay (e.g. iOS SwiftUI / UIKit).
 *
 * - `buttons`: 16-bit XInput / PadButton bitmask.
 * - `left_trigger`, `right_trigger`: normalized to [0.0f, 1.0f].
 * - `left_stick_x`, `left_stick_y`, `right_stick_x`, `right_stick_y`: normalized to [-1.0f, 1.0f],
 *   with +X right and +Y up.
 */
struct TouchPadState {
  u16 buttons = 0;
  f32 left_trigger = 0.0f;
  f32 right_trigger = 0.0f;
  f32 left_stick_x = 0.0f;
  f32 left_stick_y = 0.0f;
  f32 right_stick_x = 0.0f;
  f32 right_stick_y = 0.0f;
};

/**
 * Converts normalized touch controls into a quantized Xbox 360 PadState.
 * Out-of-range and NaN/Inf inputs are safely clamped to valid ranges.
 */
[[nodiscard]] REX_HID_API PadState NormalizeTouchState(const TouchPadState& touch);

/**
 * Merges a virtual touch overlay state with a physical controller reading (for example, a
 * Bluetooth/MFi pad reported by SDL3). Buttons are OR'd, triggers take the maximum, and each
 * stick axis selects whichever input has the larger absolute magnitude.
 */
[[nodiscard]] REX_HID_API PadState MergeTouchWithPad(const PadState& physical,
                                                     const TouchPadState& touch);

/**
 * Thread-safe virtual touch controller bridge that also implements IInputDriver so it can be
 * registered alongside SDL3InputDriver in InputSystem.
 */
class REX_HID_API TouchInputBridge final : public IInputDriver {
 public:
  static constexpr PadDeviceID kVirtualDeviceID{1};

  /// Process-wide singleton used by C/SwiftUI touch overlays and SDL3InputDriver pad slot 0.
  static TouchInputBridge& Global();

  TouchInputBridge();
  ~TouchInputBridge() override = default;

  // Host UI / SwiftUI / UIKit entry points (thread-safe).
  void SetConnected(bool connected);
  [[nodiscard]] bool IsConnected() const;

  void UpdateState(const TouchPadState& state);
  void SetButtons(u16 buttons);
  void SetTriggers(f32 left_trigger, f32 right_trigger);
  void SetSticks(f32 left_x, f32 left_y, f32 right_x, f32 right_y);
  void Reset();

  [[nodiscard]] TouchPadState GetTouchState() const;
  [[nodiscard]] PadState GetPadState() const;
  [[nodiscard]] PadState MergeWith(const PadState& physical) const;
  [[nodiscard]] PadVibration GetVibration() const;

  // IInputDriver interface.
  std::string_view GetName() const override;
  [[nodiscard]] Result<void> Initialize(IDriverContext& context) override;
  void Shutdown() override;
  u64 GetDeviceRevision() const override;
  void EnumerateDevices(std::vector<PadDevice>& out) override;
  [[nodiscard]] Result<PadState> GetDeviceState(PadDeviceID id) override;
  [[nodiscard]] Result<PadCapabilities> GetDeviceCapabilities(PadDeviceID id) override;
  [[nodiscard]] Result<void> SetDeviceVibration(PadDeviceID id,
                                                const PadVibration& vibration) override;

 private:
  explicit TouchInputBridge(bool use_global_store);
  void PublishTouchStateLocked(const TouchPadState& state) noexcept;

  bool use_global_store_ = false;
  mutable std::mutex write_mutex_;
  TouchPadState writer_state_{};
  std::atomic<u64> seq_{0};
  std::atomic<u16> state_buttons_{0};
  std::atomic<f32> state_lt_{0.0f};
  std::atomic<f32> state_rt_{0.0f};
  std::atomic<f32> state_lx_{0.0f};
  std::atomic<f32> state_ly_{0.0f};
  std::atomic<f32> state_rx_{0.0f};
  std::atomic<f32> state_ry_{0.0f};
  std::atomic<u32> vibration_packed_{0};
  std::atomic<bool> connected_{false};
  std::atomic<u64> revision_{1};
};

}  // namespace rex::hid
