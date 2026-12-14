// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/touch_input_c.h
 * @brief       Pure C ABI for pushing virtual touch gamepad inputs (e.g. from SwiftUI / UIKit).
 */

#ifndef REX_HID_TOUCH_INPUT_C_H_
#define REX_HID_TOUCH_INPUT_C_H_

#include <stdint.h>

#if defined(_WIN32)
#if defined(REX_BUILDING_BASE)
#define REX_TOUCH_C_API __declspec(dllexport)
#else
#define REX_TOUCH_C_API __declspec(dllimport)
#endif
#else
#define REX_TOUCH_C_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Snapshot of the global virtual touch gamepad state stored in rexbase.
 */
typedef struct RexTouchInputSnapshot {
  float left_stick_x;
  float left_stick_y;
  float right_stick_x;
  float right_stick_y;
  float left_trigger;
  float right_trigger;
  uint16_t buttons;
  uint8_t active;
  uint8_t reserved;
  uint64_t revision;
} RexTouchInputSnapshot;

/**
 * Updates the process-wide virtual touch controller state merged into pad slot 0.
 *
 * @param lx, ly, rx, ry  Normalized stick axes in [-1.0f, 1.0f] (+X right, +Y up).
 * @param lt, rt          Normalized triggers in [0.0f, 1.0f].
 * @param buttons         16-bit XInput / PadButton bitmask.
 * @param active          Non-zero connects/activates virtual touch input; 0 disconnects and resets.
 */
REX_TOUCH_C_API void rex_touch_input_set(float lx, float ly, float rx, float ry, float lt, float rt,
                                         uint16_t buttons, uint8_t active);

/**
 * Resets all virtual touch axes/buttons and marks the virtual touch overlay inactive.
 */
REX_TOUCH_C_API void rex_touch_input_clear(void);

/**
 * Sets whether the virtual touch overlay is connected without overwriting active axes/buttons
 * when activating (disconnection resets state).
 */
REX_TOUCH_C_API void rex_touch_input_set_connected(uint8_t active);

/**
 * Reads the current virtual touch snapshot. Returns 1 if active, 0 otherwise.
 * @param out Optional output snapshot pointer (may be NULL to query active status only).
 */
REX_TOUCH_C_API uint8_t rex_touch_input_read(RexTouchInputSnapshot* out);

/**
 * Returns the monotonic connection/device revision counter for the virtual touch overlay.
 */
REX_TOUCH_C_API uint64_t rex_touch_input_revision(void);

/**
 * Stores vibration motor values requested for the virtual touch pad (e.g. for CoreHaptics).
 */
REX_TOUCH_C_API void rex_touch_input_set_vibration(uint16_t left_motor, uint16_t right_motor);

/**
 * Reads the last requested vibration motor values for the virtual touch pad.
 */
REX_TOUCH_C_API void rex_touch_input_get_vibration(uint16_t* left_motor, uint16_t* right_motor);

/**
 * Rumble delivery callback (e.g. SwiftUI mapping to CoreHaptics / UIImpactFeedbackGenerator).
 * Invoked while an internal lock is held: it must not call rex_touch_input_set_rumble_callback,
 * rex_touch_input_notify_rumble or rex_touch_input_clear.
 */
typedef void (*RexTouchRumbleCallback)(uint32_t user_index, uint16_t left_motor,
                                       uint16_t right_motor, void* userdata);

/**
 * Registers (or with NULL, clears) the rumble callback. Once this returns, the previous callback
 * is never invoked again. rex_touch_input_clear() also clears it.
 */
REX_TOUCH_C_API void rex_touch_input_set_rumble_callback(RexTouchRumbleCallback cb, void* userdata);

/**
 * Delivers a rumble request to the registered callback. Repeats of the last delivered
 * (left, right) pair for a user index (0-3) are dropped.
 */
REX_TOUCH_C_API void rex_touch_input_notify_rumble(uint32_t user_index, uint16_t left_motor,
                                                   uint16_t right_motor);

#ifdef __cplusplus
}
#endif

#endif  // REX_HID_TOUCH_INPUT_C_H_
