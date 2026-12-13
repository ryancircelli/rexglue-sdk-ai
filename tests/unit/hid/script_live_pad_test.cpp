// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/script_live_pad_test.cpp
 * @brief       Live pad layer of the script pads (fork 4e2679e7): press, hold, stick, trigger, release.
 */
#include <chrono>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "hid/script/script_input_driver.h"

using namespace rex;
using namespace rex::hid;
using namespace rex::hid::script;

namespace {
PadState State(ScriptInputDriver& d) {
  auto s = d.GetDeviceState(PadDeviceID{ScriptInputDriver::kScriptPadBase});
  REQUIRE(s);
  return *s;
}
}  // namespace

TEST_CASE("Live pad input lands on the script pad", "[hid][script][live]") {
  ScriptInputDriver d({{}}, 35, [] { return 0.0; });  // one idle pad
  CHECK(State(d).buttons == 0);

  REQUIRE(d.press.Run("a 50"));
  CHECK(State(d).buttons == kPadA);
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  CHECK(State(d).buttons == 0);  // the tap ended after it was seen

  REQUIRE(d.hold.Run("lb+down"));
  CHECK(State(d).buttons == (kPadLeftShoulder | kPadDPadDown));
  REQUIRE(d.stick_command.Run("l 0.5 -1"));
  REQUIRE(d.trigger.Run("r 1"));
  auto g = State(d);
  CHECK(g.thumb_lx == 16384);
  CHECK(g.thumb_ly == -32767);
  CHECK(g.right_trigger == 255);
  REQUIRE(d.release.Run("all"));
  g = State(d);
  CHECK(g.buttons == 0);
  CHECK(g.thumb_lx == 0);
  CHECK(g.right_trigger == 0);

  auto key = d.press.Run("f7");  // not a pad control: left to the keyboard
  REQUIRE_FALSE(key);
  CHECK(key.error().category == ErrorCategory::kNotFound);
  CHECK_FALSE(d.press.Run("a p2"));
  CHECK_FALSE(d.stick_command.Run("l 2 0"));
}

TEST_CASE("ParseScriptFile reads standard and legacy BO2 route keys", "[hid][script]") {
  const ScriptFile std_file = ParseScriptFile(
      "# comment\n"
      "pads = 3\n"
      "look_speed = 65\n"
      "pad1 = 1:a\n"
      "p2 = 2:b\n"
      "pad3 = 3:x\n");
  CHECK(std_file.pad_count == 3);
  CHECK(std_file.look_speed == 65);
  CHECK(std_file.pads[0] == "1:a");
  CHECK(std_file.pads[1] == "2:b");
  CHECK(std_file.pads[2] == "3:x");
  CHECK(std_file.pads[3].empty());

  const ScriptFile route_file = ParseScriptFile(
      "players = 4\n"
      "BO2ZM_TEST_LOOK_SPEED = 40\n"
      "BO2ZM_TEST_BUTTONS = 5:start\n"
      "BO2ZM_TEST_BUTTONS_P2 = 6:a\n"
      "BO2ZM_TEST_BUTTONS_P3 = 7:b\n"
      "BO2ZM_TEST_BUTTONS_P4 = 8:y\n");
  CHECK(route_file.pad_count == 4);
  CHECK(route_file.look_speed == 40);
  CHECK(route_file.pads[0] == "5:start");
  CHECK(route_file.pads[1] == "6:a");
  CHECK(route_file.pads[2] == "7:b");
  CHECK(route_file.pads[3] == "8:y");
}
