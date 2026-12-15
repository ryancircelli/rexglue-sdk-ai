// SPDX-License-Identifier: 0BSD
#include <array>
#include <cmath>
#include <limits>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/hid/touch_input.h>

using namespace rex::hid;

TEST_CASE("NormalizeTouchState clamps sticks, triggers, and NaN/Inf safely", "[hid][touch]") {
  TouchPadState touch{};
  touch.buttons = static_cast<u16>(kPadA | kPadRightShoulder | kPadDPadUp);
  touch.left_trigger = 0.5f;
  touch.right_trigger = 2.5f;  // clamped to 1.0
  touch.left_stick_x = 1.0f;
  touch.left_stick_y = -1.0f;
  touch.right_stick_x = -2.0f;  // clamped to -1.0
  touch.right_stick_y = std::numeric_limits<f32>::quiet_NaN();

  const PadState pad = NormalizeTouchState(touch);
  CHECK(pad.buttons == static_cast<u16>(kPadA | kPadRightShoulder | kPadDPadUp));
  CHECK(pad.left_trigger == 128);
  CHECK(pad.right_trigger == 255);
  CHECK(pad.thumb_lx == 32767);
  CHECK(pad.thumb_ly == -32768);
  CHECK(pad.thumb_rx == -32768);
  CHECK(pad.thumb_ry == 0);

  TouchPadState neg{};
  neg.left_trigger = -0.4f;
  neg.right_trigger = std::numeric_limits<f32>::infinity();
  neg.left_stick_x = -std::numeric_limits<f32>::infinity();
  const PadState neg_pad = NormalizeTouchState(neg);
  CHECK(neg_pad.left_trigger == 0);
  CHECK(neg_pad.right_trigger == 0);
  CHECK(neg_pad.thumb_lx == 0);
}

TEST_CASE("MergeTouchWithPad combines virtual touch state with physical Bluetooth/MFi pad",
          "[hid][touch]") {
  PadState physical{};
  physical.buttons = kPadX;
  physical.left_trigger = 40;
  physical.right_trigger = 220;
  physical.thumb_lx = 24000;
  physical.thumb_ly = -5000;
  physical.thumb_rx = 0;
  physical.thumb_ry = -16000;

  TouchPadState touch{};
  touch.buttons = kPadA | kPadStart;
  touch.left_trigger = 1.0f;   // 255 > 40 -> touch wins
  touch.right_trigger = 0.2f;  // 51 < 220 -> physical wins
  touch.left_stick_x = -0.25f; // |-8192| < |24000| -> physical wins
  touch.left_stick_y = 0.5f;   // |16384| > |-5000| -> touch wins
  touch.right_stick_x = 1.0f;  // |32767| > 0 -> touch wins
  touch.right_stick_y = 0.1f;  // |3277| < |-16000| -> physical wins

  const PadState merged = MergeTouchWithPad(physical, touch);
  CHECK(merged.buttons == static_cast<u16>(kPadX | kPadA | kPadStart));
  CHECK(merged.left_trigger == 255);
  CHECK(merged.right_trigger == 220);
  CHECK(merged.thumb_lx == 24000);
  CHECK(merged.thumb_ly == 16384);
  CHECK(merged.thumb_rx == 32767);
  CHECK(merged.thumb_ry == -16000);
}

TEST_CASE("TouchInputBridge implements IInputDriver lifecycle, revision, and vibration",
          "[hid][touch]") {
  TouchInputBridge bridge;
  CHECK(bridge.GetName() == "touch");
  CHECK_FALSE(bridge.IsConnected());

  std::vector<PadDevice> devices;
  bridge.EnumerateDevices(devices);
  CHECK(devices.empty());
  CHECK_FALSE(bridge.GetDeviceState(TouchInputBridge::kVirtualDeviceID).has_value());

  const u64 rev0 = bridge.GetDeviceRevision();
  bridge.SetConnected(true);
  CHECK(bridge.IsConnected());
  CHECK(bridge.GetDeviceRevision() == rev0 + 1);

  bridge.EnumerateDevices(devices);
  REQUIRE(devices.size() == 1);
  CHECK(devices[0].id == TouchInputBridge::kVirtualDeviceID);
  CHECK(devices[0].identity.local);
  CHECK(devices[0].info.type == PadType::kX360);

  bridge.SetButtons(kPadB);
  bridge.SetTriggers(0.0f, 1.0f);
  bridge.SetSticks(0.5f, -0.5f, 0.0f, 1.0f);

  const auto state = bridge.GetDeviceState(TouchInputBridge::kVirtualDeviceID);
  REQUIRE(state.has_value());
  CHECK(state->buttons == kPadB);
  CHECK(state->left_trigger == 0);
  CHECK(state->right_trigger == 255);
  CHECK(state->thumb_lx == 16384);
  CHECK(state->thumb_ly == -16384);
  CHECK(state->thumb_ry == 32767);

  const auto caps = bridge.GetDeviceCapabilities(TouchInputBridge::kVirtualDeviceID);
  REQUIRE(caps.has_value());
  CHECK((caps->supported.buttons & kPadA) != 0);
  CHECK(caps->motors.left_motor == 0xFFFF);

  const PadVibration vib{12000, 45000};
  REQUIRE(bridge.SetDeviceVibration(TouchInputBridge::kVirtualDeviceID, vib).has_value());
  CHECK(bridge.GetVibration().left_motor == 12000);
  CHECK(bridge.GetVibration().right_motor == 45000);

  PadState physical{};
  physical.buttons = kPadY;
  const PadState merged = bridge.MergeWith(physical);
  CHECK(merged.buttons == static_cast<u16>(kPadY | kPadB));

  bridge.Shutdown();
  CHECK_FALSE(bridge.IsConnected());
  CHECK(bridge.GetDeviceRevision() == rev0 + 2);
  CHECK(bridge.MergeWith(physical).buttons == kPadY);
}

TEST_CASE("C ABI rex_touch_input_set and rex_touch_input_clear drive TouchInputBridge::Global",
          "[hid][touch]") {
  struct ClearGuard {
    ~ClearGuard() { rex_touch_input_clear(); }
  } guard;

  rex_touch_input_clear();
  auto& global = TouchInputBridge::Global();
  CHECK_FALSE(global.IsConnected());

  rex_touch_input_set(0.5f, -0.25f, -1.0f, 1.0f, 0.2f, 0.8f,
                      static_cast<uint16_t>(kPadA | kPadRightShoulder), 1);
  CHECK(global.IsConnected());

  const PadState pad = global.GetPadState();
  CHECK(pad.buttons == static_cast<u16>(kPadA | kPadRightShoulder));
  CHECK(pad.left_trigger == 51);
  CHECK(pad.right_trigger == 204);
  CHECK(pad.thumb_lx == 16384);
  CHECK(pad.thumb_ly == -8192);
  CHECK(pad.thumb_rx == -32768);
  CHECK(pad.thumb_ry == 32767);

  rex_touch_input_set(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0);
  CHECK_FALSE(global.IsConnected());
  CHECK(global.GetPadState().buttons == 0);
}

#include <atomic>
#include <thread>

#include <rex/hid/touch_input_c.h>

namespace {
struct RumbleLog {
  std::vector<std::array<uint32_t, 3>> calls;
  static void Cb(uint32_t user, uint16_t l, uint16_t r, void* ud) {
    static_cast<RumbleLog*>(ud)->calls.push_back({user, l, r});
  }
};
}  // namespace

TEST_CASE("rumble callback delivers, dedupes, and clears", "[hid][touch][rumble]") {
  rex_touch_input_clear();
  RumbleLog log;
  rex_touch_input_set_rumble_callback(&RumbleLog::Cb, &log);

  rex_touch_input_notify_rumble(0, 0, 0);  // idle -> dropped
  rex_touch_input_notify_rumble(0, 100, 200);
  rex_touch_input_notify_rumble(0, 100, 200);  // duplicate -> dropped
  rex_touch_input_notify_rumble(1, 100, 200);  // other user -> delivered
  rex_touch_input_notify_rumble(0, 100, 201);
  rex_touch_input_notify_rumble(9, 1, 1);  // out-of-range user -> dropped
  REQUIRE(log.calls.size() == 3);
  CHECK(log.calls[0] == std::array<uint32_t, 3>{0, 100, 200});
  CHECK(log.calls[1] == std::array<uint32_t, 3>{1, 100, 200});

  // clear() sends a final stop for non-idle users, then detaches the callback.
  rex_touch_input_clear();
  REQUIRE(log.calls.size() == 5);
  CHECK(log.calls[3] == std::array<uint32_t, 3>{0, 0, 0});
  CHECK(log.calls[4] == std::array<uint32_t, 3>{1, 0, 0});
  rex_touch_input_notify_rumble(0, 5, 5);
  CHECK(log.calls.size() == 5);
}

TEST_CASE("rumble set_vibration routes to callback; null clears", "[hid][touch][rumble]") {
  rex_touch_input_clear();
  RumbleLog log;
  rex_touch_input_set_rumble_callback(&RumbleLog::Cb, &log);
  rex_touch_input_set_vibration(10, 20);
  rex_touch_input_set_rumble_callback(nullptr, nullptr);
  rex_touch_input_set_vibration(30, 40);
  REQUIRE(log.calls.size() == 1);
  CHECK(log.calls[0] == std::array<uint32_t, 3>{0, 10, 20});
  rex_touch_input_clear();
}

TEST_CASE("rumble callback is thread safe", "[hid][touch][rumble]") {
  rex_touch_input_clear();
  std::atomic<int> count{0};
  rex_touch_input_set_rumble_callback(
      [](uint32_t, uint16_t, uint16_t, void* ud) { ++*static_cast<std::atomic<int>*>(ud); },
      &count);
  std::vector<std::thread> threads;
  for (uint16_t t = 0; t < 4; ++t) {
    threads.emplace_back([t] {
      for (uint16_t i = 1; i <= 500; ++i) {
        rex_touch_input_notify_rumble(t, i, t);
      }
    });
  }
  for (auto& th : threads) th.join();
  CHECK(count.load() == 4 * 500);  // each user's sequence is strictly changing
  rex_touch_input_set_rumble_callback(nullptr, nullptr);
  rex_touch_input_clear();
}

TEST_CASE("TouchInputBridge lock-free polling delivers tear-free snapshots under concurrent writers",
          "[hid][touch][concurrent]") {
  TouchInputBridge bridge;
  bridge.SetConnected(true);

  std::atomic<bool> done{false};
  std::atomic<u64> tears{0};
  std::atomic<u64> total_reads{0};

  std::thread writer([&] {
    for (u32 i = 1; i <= 40000; ++i) {
      const u16 lo = static_cast<u16>(i & 0xFFu);
      const u16 hi = static_cast<u16>((i >> 8) & 0xFFu);
      const f32 lt = static_cast<f32>(lo) / 255.0f;
      const f32 rt = static_cast<f32>(hi) / 255.0f;
      TouchPadState s{};
      s.buttons = static_cast<u16>((hi << 8) | lo);
      s.left_trigger = lt;
      s.right_trigger = rt;
      s.left_stick_x = lt;
      s.left_stick_y = -lt;
      s.right_stick_x = rt;
      s.right_stick_y = -rt;
      bridge.UpdateState(s);

      const u16 motor = static_cast<u16>(i & 0xFFFFu);
      [[maybe_unused]] auto vib_ok =
          bridge.SetDeviceVibration(TouchInputBridge::kVirtualDeviceID,
                                    PadVibration{motor, static_cast<u16>(~motor)});
    }
    done.store(true, std::memory_order_release);
  });

  std::vector<std::thread> poll_threads;
  poll_threads.reserve(4);
  for (u32 slot = 0; slot < 4; ++slot) {
    poll_threads.emplace_back([&] {
      PadState physical{};
      physical.buttons = 0;
      while (!done.load(std::memory_order_acquire)) {
        const TouchPadState snap = bridge.GetTouchState();
        const u16 lo = static_cast<u16>(snap.buttons & 0xFFu);
        const u16 hi = static_cast<u16>((snap.buttons >> 8) & 0xFFu);
        const long lt_q = std::lround(snap.left_trigger * 255.0f);
        const long rt_q = std::lround(snap.right_trigger * 255.0f);
        if (lt_q != lo || rt_q != hi || snap.left_stick_x != snap.left_trigger ||
            snap.left_stick_y != -snap.left_trigger || snap.right_stick_x != snap.right_trigger ||
            snap.right_stick_y != -snap.right_trigger) {
          tears.fetch_add(1, std::memory_order_relaxed);
          break;
        }

        const auto dev = bridge.GetDeviceState(TouchInputBridge::kVirtualDeviceID);
        if (!dev || dev->left_trigger != (dev->buttons & 0xFFu) ||
            dev->right_trigger != ((dev->buttons >> 8) & 0xFFu)) {
          tears.fetch_add(1, std::memory_order_relaxed);
          break;
        }

        const PadState merged = bridge.MergeWith(physical);
        if (merged.left_trigger != (merged.buttons & 0xFFu) ||
            merged.right_trigger != ((merged.buttons >> 8) & 0xFFu)) {
          tears.fetch_add(1, std::memory_order_relaxed);
          break;
        }

        const PadVibration vib = bridge.GetVibration();
        const bool valid_vib = (vib.left_motor == 0 && vib.right_motor == 0) ||
                               (vib.right_motor == static_cast<u16>(~vib.left_motor));
        if (!valid_vib) {
          tears.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        total_reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  writer.join();
  for (auto& th : poll_threads) {
    th.join();
  }
  CHECK(tears.load() == 0);
  CHECK(total_reads.load() > 0);
}
