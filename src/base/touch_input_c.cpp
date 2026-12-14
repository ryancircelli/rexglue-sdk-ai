// SPDX-License-Identifier: 0BSD
/**
 * @file        base/touch_input_c.cpp
 * @brief       Process-wide C ABI backing store for virtual touch gamepad input (tier-0 rexbase).
 */

#include <rex/hid/touch_input_c.h>

#include <array>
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

constexpr uint32_t kRumbleUsers = 4;

// Held across the callback so clearing it guarantees no in-flight call keeps stale userdata.
struct RumbleSink {
  std::mutex mutex;
  RexTouchRumbleCallback cb = nullptr;
  void* userdata = nullptr;
  std::array<uint32_t, kRumbleUsers> last{};  // (left << 16) | right; 0 matches the idle state
};

RumbleSink& Sink() {
  static RumbleSink sink;
  return sink;
}

void NotifyRumble(uint32_t user, uint16_t left, uint16_t right) {
  if (user >= kRumbleUsers) {
    return;
  }
  auto& sink = Sink();
  std::lock_guard lock(sink.mutex);
  const uint32_t packed = (static_cast<uint32_t>(left) << 16) | right;
  if (sink.last[user] == packed) {
    return;
  }
  sink.last[user] = packed;
  if (sink.cb) {
    sink.cb(user, left, right, sink.userdata);
  }
}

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
  {
    // Final stop so a haptic never outlives the title, then drop the callback (title switch).
    auto& sink = Sink();
    std::lock_guard lock(sink.mutex);
    if (sink.cb) {
      for (uint32_t i = 0; i < kRumbleUsers; ++i) {
        if (sink.last[i] != 0) {
          sink.cb(i, 0, 0, sink.userdata);
        }
      }
    }
    sink.last.fill(0);
    sink.cb = nullptr;
    sink.userdata = nullptr;
  }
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
  NotifyRumble(0, left_motor, right_motor);  // the virtual pad is always user 0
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

REX_TOUCH_C_API void rex_touch_input_set_rumble_callback(RexTouchRumbleCallback cb,
                                                         void* userdata) {
  auto& sink = Sink();
  std::lock_guard lock(sink.mutex);
  sink.cb = cb;
  sink.userdata = cb ? userdata : nullptr;
}

REX_TOUCH_C_API void rex_touch_input_notify_rumble(uint32_t user_index, uint16_t left_motor,
                                                   uint16_t right_motor) {
  NotifyRumble(user_index, left_motor, right_motor);
}

}  // extern "C"
