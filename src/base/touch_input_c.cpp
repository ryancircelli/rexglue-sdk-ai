// SPDX-License-Identifier: 0BSD
/**
 * @file        base/touch_input_c.cpp
 * @brief       Process-wide C ABI backing store for virtual touch gamepad input (tier-0 rexbase).
 */

#include <rex/hid/touch_input_c.h>

#include <atomic>
#include <mutex>

namespace {

struct GlobalTouchStore {
  std::mutex mutex;
  RexTouchInputSnapshot snapshot{};
  uint16_t left_motor = 0;
  uint16_t right_motor = 0;
  std::atomic<uint8_t> active{0};
  std::atomic<uint64_t> revision{1};
};

GlobalTouchStore& Store() {
  static GlobalTouchStore store;
  return store;
}

}  // namespace

extern "C" {

REX_TOUCH_C_API void rex_touch_input_set(float lx, float ly, float rx, float ry, float lt, float rt,
                                         uint16_t buttons, uint8_t active) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  const uint8_t next_active = active ? 1u : 0u;
  const uint8_t prev_active = store.active.exchange(next_active, std::memory_order_acq_rel);
  if (!next_active) {
    store.snapshot = {};
    store.left_motor = 0;
    store.right_motor = 0;
  } else {
    store.snapshot.left_stick_x = lx;
    store.snapshot.left_stick_y = ly;
    store.snapshot.right_stick_x = rx;
    store.snapshot.right_stick_y = ry;
    store.snapshot.left_trigger = lt;
    store.snapshot.right_trigger = rt;
    store.snapshot.buttons = buttons;
    store.snapshot.active = 1u;
  }
  if (prev_active != next_active) {
    store.revision.fetch_add(1, std::memory_order_acq_rel);
  }
}

REX_TOUCH_C_API void rex_touch_input_clear(void) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  store.snapshot = {};
  store.left_motor = 0;
  store.right_motor = 0;
  const uint8_t prev_active = store.active.exchange(0u, std::memory_order_acq_rel);
  if (prev_active != 0u) {
    store.revision.fetch_add(1, std::memory_order_acq_rel);
  }
}

REX_TOUCH_C_API void rex_touch_input_set_connected(uint8_t active) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  const uint8_t next_active = active ? 1u : 0u;
  const uint8_t prev_active = store.active.exchange(next_active, std::memory_order_acq_rel);
  if (!next_active) {
    store.snapshot = {};
    store.left_motor = 0;
    store.right_motor = 0;
  } else {
    store.snapshot.active = 1u;
  }
  if (prev_active != next_active) {
    store.revision.fetch_add(1, std::memory_order_acq_rel);
  }
}

REX_TOUCH_C_API uint8_t rex_touch_input_read(RexTouchInputSnapshot* out) {
  auto& store = Store();
  const uint8_t is_active = store.active.load(std::memory_order_acquire);
  if (!out) {
    return is_active;
  }
  std::lock_guard lock(store.mutex);
  *out = store.snapshot;
  out->active = store.active.load(std::memory_order_acquire);
  out->revision = store.revision.load(std::memory_order_acquire);
  return out->active;
}

REX_TOUCH_C_API uint64_t rex_touch_input_revision(void) {
  return Store().revision.load(std::memory_order_acquire);
}

REX_TOUCH_C_API void rex_touch_input_set_vibration(uint16_t left_motor, uint16_t right_motor) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  store.left_motor = left_motor;
  store.right_motor = right_motor;
}

REX_TOUCH_C_API void rex_touch_input_get_vibration(uint16_t* left_motor, uint16_t* right_motor) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  if (left_motor) {
    *left_motor = store.left_motor;
  }
  if (right_motor) {
    *right_motor = store.right_motor;
  }
}

}  // extern "C"
