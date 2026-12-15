/**
 * @file        tests/unit/hid/input_system_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "input_harness.h"
#include "../ui/ui_harness.h"

#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/input_keys.h>
#include <rex/hid/binding.h>
#include <rex/logging/logger.h>

using namespace rex::test_input;

namespace {

constexpr rex::hid::KeystrokeSource kAllSources =
    rex::hid::KeystrokeSource::kPad | rex::hid::KeystrokeSource::kKeyboard;

class WarningSink final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    std::lock_guard lock(mutex_);
    lines_.emplace_back(message.text);
  }

  void Flush() override {}

  std::vector<std::string> Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(lines_, {});
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

}  // namespace

REX_TEST_CASE("missing input driver keeps the others", "[hid]") {
  Run("nosuch,fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 1)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto first = input.GetState(0);
    REQUIRE(first.has_value());
    CHECK(first->state.buttons == rex::hid::kPadA);
    auto second = input.GetState(1);
    REQUIRE(second.has_value());
    CHECK(second->state.buttons == rex::hid::kPadB);
  });
}

REX_TEST_CASE("one pad seen by two drivers appears once", "[hid]") {
  Run("fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 0)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto first = input.GetState(0);
    REQUIRE(first.has_value());
    CHECK(first->state.buttons == rex::hid::kPadA);
    CHECK_FALSE(input.GetState(1).has_value());
    CHECK(input.GetState(1).error().category == rex::ErrorCategory::kNotFound);
  });
}

REX_TEST_CASE("a pad of the driver listed first wins", "[hid]") {
  Run("fake_b,fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 0)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto reading = input.GetState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == rex::hid::kPadB);
  });
}

REX_TEST_CASE("two pads with ids reversed against the slots keep their users", "[hid]") {
  Run("fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 1), MakePad(2, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    g_fake[0].states[2] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(5, 0), MakePad(6, 1)};
    g_fake[1].states[5] = Buttons(rex::hid::kPadX);
    g_fake[1].states[6] = Buttons(rex::hid::kPadY);
    auto user0 = input.GetState(0);
    auto user1 = input.GetState(1);
    REQUIRE(user0.has_value());
    REQUIRE(user1.has_value());
    CHECK(user0->state.buttons == rex::hid::kPadA);
    CHECK(user1->state.buttons == rex::hid::kPadB);
    CHECK_FALSE(input.GetState(2).has_value());
  });
}

REX_TEST_CASE("guide masked when off", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadGuide | rex::hid::kPadA);
    auto masked = input.GetState(0);
    REQUIRE(masked.has_value());
    CHECK(masked->state.buttons == rex::hid::kPadA);
    auto caps = input.GetCapabilities(0);
    REQUIRE(caps.has_value());
    CHECK((caps->supported.buttons & rex::hid::kPadGuide) == 0);

    REQUIRE(input.GetSettings().guide_button.Set(true));
    auto shown = input.GetState(0);
    REQUIRE(shown.has_value());
    CHECK(shown->state.buttons == (rex::hid::kPadGuide | rex::hid::kPadA));
    CHECK((input.GetCapabilities(0)->supported.buttons & rex::hid::kPadGuide) != 0);
  });
}

REX_TEST_CASE("keystrokes respect the UI block", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());

    input.AcquireUIBlock();
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    CHECK(input.GetState(0)->state.buttons == 0);

    input.ReleaseUIBlock();
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    CHECK(input.GetState(0)->state.buttons == 0);

    g_fake[0].states[1] = Buttons(0);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    auto pressed = input.GetKeystroke(0, kAllSources);
    REQUIRE(pressed.has_value());
    CHECK((pressed->flags & 0x0001) != 0);
    CHECK(pressed->user == 0);
  });
}

REX_TEST_CASE("any user takes a keystroke from the user that has one", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1), MakePad(3, 2)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].states[2] = Buttons(0);
    g_fake[0].states[3] = Buttons(rex::hid::kPadStart);
    auto stroke = input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, kAllSources);
    REQUIRE(stroke.has_value());
    CHECK(stroke->user == 2);
  });
}

REX_TEST_CASE("packet never goes back", "[hid]") {
  Run("fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, -1)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadA);
    const u32 first = input.GetState(0)->packet;
    CHECK(input.GetState(0)->packet == first);

    g_fake[0].devices.clear();
    g_fake[0].states.clear();
    g_fake[0].revision++;
    const u32 second = input.GetState(0)->packet;
    CHECK(second > first);

    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[0].revision++;
    g_fake[1].devices.clear();
    g_fake[1].states.clear();
    g_fake[1].revision++;
    CHECK(input.GetState(0)->packet > second);
  });
}

REX_TEST_CASE("unplug sends one disconnect", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    std::vector<std::pair<u32, bool>> events;
    auto watch = input.OnConnectionChange(
        [&](u32 user, bool connected) { events.emplace_back(user, connected); });
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    REQUIRE(events.size() == 1);
    CHECK(events[0] == std::pair<u32, bool>{0, true});

    g_fake[0].devices.clear();
    g_fake[0].states.clear();
    g_fake[0].revision++;
    REQUIRE(input.GetState(0).has_value());
    REQUIRE(input.GetState(0).has_value());
    REQUIRE(events.size() == 2);
    CHECK(events[1] == std::pair<u32, bool>{0, false});
  });
}

REX_TEST_CASE("idle pad answers user 0", "[hid]") {
  Run("none", [](rex::hid::IInputSystem& input) {
    auto reading = input.GetState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == 0);
    CHECK(reading->state.thumb_lx == 0);
    CHECK_FALSE(input.GetState(1).has_value());
    CHECK_FALSE(input.GetPadInfo(0).has_value());
    CHECK(input.GetCapabilities(0).has_value());
    CHECK(input.SetVibration(0, {}).has_value());
  });
}

REX_TEST_CASE("connection callback holds no lock", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    bool answered = false;
    auto watch = input.OnConnectionChange([&](u32 user, bool) {
      [[maybe_unused]] auto polled = input.GetState(user);
      answered = true;
    });
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    CHECK(answered);
  });
}

REX_TEST_CASE("a destroyed watch gets no more calls", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    int calls = 0;
    {
      auto watch = input.OnConnectionChange([&](u32, bool) { ++calls; });
    }
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    CHECK(calls == 0);
  });
}

REX_TEST_CASE("vibration follows the setting", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    rex::hid::PadVibration motors;
    motors.left_motor = 100;
    motors.right_motor = 200;
    REQUIRE(input.SetVibration(0, motors).has_value());
    REQUIRE(g_fake[0].vibrations.size() == 1);
    CHECK(g_fake[0].vibrations[0].left_motor == 100);

    REQUIRE(input.GetSettings().vibration.Set(false));
    REQUIRE(input.SetVibration(0, motors).has_value());
    CHECK(g_fake[0].vibrations.back().left_motor == 0);
  });
}

REX_TEST_CASE("API serves the input system only while the app runs", "[hid]") {
  g_fake = {};
  InputApp app("none");
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == nullptr);
  REQUIRE(app.Start());
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == &app.GetInput());
  app.Finish();
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == nullptr);
}

REX_TEST_CASE("keyboard and mouse feed a pad when enabled", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.IsKeyDown(rex::VirtualKey::kW));
  auto reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.thumb_ly == INT16_MAX);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK_FALSE(input.IsKeyDown(rex::VirtualKey::kW));
  CHECK(input.GetState(0)->state.thumb_ly == 0);
  app.Shutdown();
}

REX_TEST_CASE("an unfocused window keeps the controller and drops the keyboard", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.Shutdown();
}

REX_TEST_CASE("an overlay that asks for exclusive input blocks the pad before any event", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  rex::hid::IInputSystem& input = app.GetInput();
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.GetUI().ShowOverlay("console", true);
  CHECK(input.GetState(0)->state.buttons == 0);
  app.GetUI().ShowOverlay("console", false);
  CHECK(input.GetState(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(0);
  CHECK(input.GetState(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.Shutdown();
}

REX_TEST_CASE("a passive overlay leaves the pad to the title", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  rex::hid::IInputSystem& input = app.GetInput();
  app.GetUI().ShowOverlay("debug", true);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.GetUI().ShowOverlay("debug", false);
  app.Shutdown();
}

REX_TEST_CASE("dropping the guard removes the pointer mode listener", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  int calls = 0;
  {
    auto listener_guard = input.SetPointerModeListener([&] { ++calls; });
    input.SetPointerMode(rex::PointerMode::kLocked);
    CHECK(calls == 1);
  }
  input.SetPointerMode(rex::PointerMode::kFree);
  CHECK(calls == 1);
  app.Shutdown();
}

REX_TEST_CASE("an old guard does not clear a newer pointer mode listener", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  int first_calls = 0;
  int second_calls = 0;
  auto first = input.SetPointerModeListener([&] { ++first_calls; });
  auto second = input.SetPointerModeListener([&] { ++second_calls; });
  first.Reset();
  input.SetPointerMode(rex::PointerMode::kLocked);
  CHECK(first_calls == 0);
  CHECK(second_calls == 1);
  second.Reset();
  app.Shutdown();
}

REX_TEST_CASE("a bad key binding warns and keeps the previous keys", "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  WarningSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_lstick_up",
                                 "Space,NoSuchKey"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  REX_LOGGER().Flush();
  sink_guard.Reset();

  const std::vector<std::string> lines = sink.Take();
  size_t warned = 0;
  for (const std::string& line : lines) {
    if (line.find("keybind_lstick_up") != std::string::npos &&
        line.find("NoSuchKey") != std::string::npos) {
      ++warned;
    }
  }
  CHECK(warned == 1);
  auto reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a key binding written at run time moves the pad stick", "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_lstick_up", "Shift+G"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.GetState(0)->state.thumb_ly == 0);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kG);
  app.Pump();
  CHECK(input.GetState(0)->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a pad keystroke stays queued while only the keyboard is asked for", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1), MakePad(3, 2)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].states[2] = Buttons(0);
    g_fake[0].states[3] = Buttons(rex::hid::kPadStart);
    CHECK_FALSE(
        input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, rex::hid::KeystrokeSource::kKeyboard)
            .has_value());
    auto stroke =
        input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, rex::hid::KeystrokeSource::kPad);
    REQUIRE(stroke.has_value());
    CHECK(stroke->user == 2);
  });
}

REX_TEST_CASE("a keyboard keystroke stays queued while only the pad is asked for", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_passthrough.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK_FALSE(input.GetKeystroke(0, rex::hid::KeystrokeSource::kPad).has_value());
  auto stroke = input.GetKeystroke(0, rex::hid::KeystrokeSource::kKeyboard);
  REQUIRE(stroke.has_value());
  CHECK(stroke->virtual_key != 0);
  CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
  app.Shutdown();
}

REX_TEST_CASE("a pad that reconnects gets its player back", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    auto pad = [](u64 id, const char* serial) {
      auto device = MakePad(id, -1);
      device.identity.vendor = 0x045e;
      device.identity.product = 0x028e;  // no serial: a 360 wireless receiver pad
      device.identity.serial = serial;
      return device;
    };
    auto set = [](std::vector<rex::hid::PadDevice> devices) {
      g_fake[0].devices = std::move(devices);
      g_fake[0].states.clear();
      for (const auto& device : g_fake[0].devices) {
        g_fake[0].states[device.id.value] = Buttons(static_cast<u16>(device.id.value));
      }
      g_fake[0].revision++;
    };
    auto user_of = [&](u16 id) {
      for (u32 user = 0; user < 4; ++user) {
        const auto state = input.GetState(user);
        if (state && state->state.buttons == id) return static_cast<i32>(user);
      }
      return -1;
    };
    set({pad(1, "A"), pad(2, "B"), pad(4, "")});
    REQUIRE(user_of(1) == 0);
    REQUIRE(user_of(2) == 1);
    REQUIRE(user_of(4) == 2);
    set({pad(1, "A"), pad(4, "")});  // B leaves
    REQUIRE(user_of(1) == 0);
    set({pad(1, "A"), pad(4, ""), pad(8, "C")});  // a new pad skips the player B waits for
    CHECK(user_of(8) == 3);
    set({pad(1, "A"), pad(8, "C")});  // the receiver pad leaves
    REQUIRE(user_of(8) == 3);
    set({pad(1, "A"), pad(8, "C"), pad(32, ""), pad(16, "B")});  // both come back, new ids
    CHECK(user_of(16) == 1);
    CHECK(user_of(32) == 2);
  });
}

REX_TEST_CASE("scaled radial deadzone is symmetric across all four quadrants and axis swap",
              "[hid][deadzone]") {
  for (const f64 dz : {0.08, 0.15, 0.25}) {
    const std::pair<i16, i16> samples[] = {
        {1000, 0},      {3000, 2000},   {6000, 4000},  {10000, 0},
        {12000, 12000}, {18000, 9000},  {24000, 6000}, {20000, 20000},
    };
    for (const auto [sx, sy] : samples) {
      i16 x_pp = sx, y_pp = sy;
      i16 x_np = static_cast<i16>(-sx), y_np = sy;
      i16 x_pn = sx, y_pn = static_cast<i16>(-sy);
      i16 x_nn = static_cast<i16>(-sx), y_nn = static_cast<i16>(-sy);
      i16 x_sw = sy, y_sw = sx;

      rex::hid::ApplyRadialDeadzone(x_pp, y_pp, dz);
      rex::hid::ApplyRadialDeadzone(x_np, y_np, dz);
      rex::hid::ApplyRadialDeadzone(x_pn, y_pn, dz);
      rex::hid::ApplyRadialDeadzone(x_nn, y_nn, dz);
      rex::hid::ApplyRadialDeadzone(x_sw, y_sw, dz);

      CHECK(x_np == -x_pp);
      CHECK(y_np == y_pp);
      CHECK(x_pn == x_pp);
      CHECK(y_pn == -y_pp);
      CHECK(x_nn == -x_pp);
      CHECK(y_nn == -y_pp);
      CHECK(x_sw == y_pp);
      CHECK(y_sw == x_pp);
    }
  }
}

REX_TEST_CASE("scaled radial deadzone enforces circular zero-drift floor", "[hid][deadzone]") {
  constexpr f64 kDz = 0.10;  // radius = 3276.7

  // Cardinal and diagonal drift inside the deadzone circle collapse to (0, 0) in all quadrants.
  const std::pair<i16, i16> inside[] = {
      {0, 0},         {3276, 0},      {-3276, 0},    {0, 3276},
      {0, -3276},     {2316, 2316},   {-2316, 2316}, {2316, -2316},
      {-2316, -2316}, {1500, -2800},
  };
  for (const auto [sx, sy] : inside) {
    i16 x = sx;
    i16 y = sy;
    rex::hid::ApplyRadialDeadzone(x, y, kDz);
    CHECK(x == 0);
    CHECK(y == 0);
  }

  // Diagonal outside the circle (r = 3677 > 3276.7) survives even though each axis < 3276.
  i16 dx = 2600;
  i16 dy = -2600;
  rex::hid::ApplyRadialDeadzone(dx, dy, kDz);
  CHECK(dx > 0);
  CHECK(dy == -dx);

  // Deadzone 0 and NaN pass raw values through; deadzone 1.0 zeros the entire range.
  i16 raw_x = 1234;
  i16 raw_y = -2345;
  rex::hid::ApplyRadialDeadzone(raw_x, raw_y, 0.0);
  CHECK(raw_x == 1234);
  CHECK(raw_y == -2345);
  rex::hid::ApplyRadialDeadzone(raw_x, raw_y, std::numeric_limits<f64>::quiet_NaN());
  CHECK(raw_x == 1234);
  CHECK(raw_y == -2345);
  rex::hid::ApplyRadialDeadzone(raw_x, raw_y, 1.0);
  CHECK(raw_x == 0);
  CHECK(raw_y == 0);
}

REX_TEST_CASE("scaled radial deadzone rescales smoothly with zero dead-band snap",
              "[hid][deadzone]") {
  constexpr f64 kDz = 0.20;  // radius = 6553.4

  // Just outside boundary starts near 0 instead of snapping to 6554.
  i16 edge_x = 6554;
  i16 edge_y = 0;
  rex::hid::ApplyRadialDeadzone(edge_x, edge_y, kDz);
  CHECK(edge_x >= 0);
  CHECK(edge_x <= 3);
  CHECK(edge_y == 0);

  // Midpoint between deadzone (0.2) and full deflection (1.0) maps to 0.5 of full range.
  i16 mid_x = 19660;
  i16 mid_y = 0;
  rex::hid::ApplyRadialDeadzone(mid_x, mid_y, kDz);
  CHECK(std::abs(mid_x - 16384) <= 1);
  CHECK(mid_y == 0);

  // Monotonicity and bounded step size across entire cardinal sweep [0..32767].
  i16 prev = 0;
  for (i32 raw = 0; raw <= 32767; ++raw) {
    i16 x = static_cast<i16>(raw);
    i16 y = 0;
    rex::hid::ApplyRadialDeadzone(x, y, kDz);
    REQUIRE(x >= prev);
    REQUIRE(x - prev <= 2);
    prev = x;
  }
  CHECK(prev == 32767);

  // Monotonicity and bounded step size across 45-degree diagonal sweep [0..23170].
  i16 prev_diag = 0;
  for (i32 t = 0; t <= 23170; ++t) {
    i16 x = static_cast<i16>(t);
    i16 y = static_cast<i16>(t);
    rex::hid::ApplyRadialDeadzone(x, y, kDz);
    REQUIRE(x == y);
    REQUIRE(x >= prev_diag);
    REQUIRE(x - prev_diag <= 2);
    prev_diag = x;
  }
  CHECK(prev_diag == 23170);
}

REX_TEST_CASE("scaled radial deadzone preserves full cardinal and diagonal deflection",
              "[hid][deadzone]") {
  const std::pair<i16, i16> full_cases[] = {
      {32767, 0},     {-32768, 0},     {0, 32767},      {0, -32768},
      {32767, 32767}, {-32768, -32768}, {23170, 23170}, {-23170, 23170},
      {32767, 16000}, {-32768, -16000},
  };
  for (const f64 dz : {0.08, 0.15, 0.30}) {
    for (const auto [sx, sy] : full_cases) {
      i16 x = sx;
      i16 y = sy;
      rex::hid::ApplyRadialDeadzone(x, y, dz);
      CHECK(x == sx);
      CHECK(y == sy);
    }
  }
}

REX_TEST_CASE("hid.stick_deadzone combines with per-stick deadzones in a single pass",
              "[hid][deadzone]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    rex::hid::PadState raw{};
    raw.thumb_lx = 1500;
    raw.thumb_ly = -1500;
    raw.thumb_rx = 20000;
    raw.thumb_ry = -10000;
    g_fake[0].states[1] = raw;

    // Defaults are 0.0: raw behavior preserved.
    CHECK(input.GetSettings().stick_deadzone.Get() == 0.0);
    auto initial = input.GetState(0);
    REQUIRE(initial.has_value());
    CHECK(initial->state.thumb_lx == 1500);
    CHECK(initial->state.thumb_ly == -1500);
    CHECK(initial->state.thumb_rx == 20000);
    CHECK(initial->state.thumb_ry == -10000);

    // Enabling hid.stick_deadzone applies to both sticks once.
    REQUIRE(input.GetSettings().stick_deadzone.Set(0.10));
    auto with_shared = input.GetState(0);
    REQUIRE(with_shared.has_value());
    CHECK(with_shared->state.thumb_lx == 0);
    CHECK(with_shared->state.thumb_ly == 0);
    i16 exp_rx = 20000, exp_ry = -10000;
    rex::hid::ApplyRadialDeadzone(exp_rx, exp_ry, 0.10);
    CHECK(with_shared->state.thumb_rx == exp_rx);
    CHECK(with_shared->state.thumb_ry == exp_ry);

    // Raising right_stick_deadzone above stick_deadzone uses max() in a single pass (no double-apply).
    REQUIRE(input.GetSettings().right_stick_deadzone.Set(0.25));
    auto with_right = input.GetState(0);
    REQUIRE(with_right.has_value());
    CHECK(with_right->state.thumb_lx == 0);
    CHECK(with_right->state.thumb_ly == 0);
    i16 exp_rx2 = 20000, exp_ry2 = -10000;
    rex::hid::ApplyRadialDeadzone(exp_rx2, exp_ry2, 0.25);
    CHECK(with_right->state.thumb_rx == exp_rx2);
    CHECK(with_right->state.thumb_ry == exp_ry2);
  });
}

REX_TEST_CASE("InputSystem GetState and GetUIState are safe under concurrent polling",
              "[hid][concurrent]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1), MakePad(3, 2), MakePad(4, 3)};
    for (u64 i = 1; i <= 4; ++i) {
      rex::hid::PadState s{};
      s.buttons = static_cast<u16>(rex::hid::kPadA << (i - 1));
      s.thumb_lx = static_cast<i16>(5000 * static_cast<i32>(i));
      s.thumb_ly = static_cast<i16>(-4000 * static_cast<i32>(i));
      g_fake[0].states[i] = s;
    }
    // Prime device refresh once before spawning concurrent pollers.
    for (u32 u = 0; u < 4; ++u) {
      REQUIRE(input.GetState(u).has_value());
    }

    std::atomic<bool> stop{false};
    std::atomic<u64> errors{0};

    // Live deadzone updater running concurrently with pollers.
    std::thread config_writer([&] {
      const f64 values[] = {0.0, 0.08, 0.15, 0.25};
      for (int iter = 0; iter < 400; ++iter) {
        [[maybe_unused]] auto ok = input.GetSettings().stick_deadzone.Set(values[iter & 3]);
      }
      stop.store(true, std::memory_order_release);
    });

    std::vector<std::thread> pollers;
    for (u32 u = 0; u < 4; ++u) {
      pollers.emplace_back([&, u] {
        u32 last_packet = 0;
        const u16 expected_btn = static_cast<u16>(rex::hid::kPadA << u);
        int polls = 0;
        while (!stop.load(std::memory_order_acquire) || polls < 2000) {
          auto reading = input.GetState(u);
          if (!reading || reading->state.buttons != expected_btn ||
              reading->packet < last_packet) {
            errors.fetch_add(1, std::memory_order_relaxed);
            break;
          }
          last_packet = reading->packet;
          if ((polls & 15) == 0) {
            auto ui_state = input.GetUIState(u);
            if (!ui_state || ui_state->buttons != expected_btn) {
              errors.fetch_add(1, std::memory_order_relaxed);
              break;
            }
          }
          ++polls;
        }
      });
    }

    config_writer.join();
    for (auto& th : pollers) {
      th.join();
    }
    CHECK(errors.load() == 0);
  });
}
