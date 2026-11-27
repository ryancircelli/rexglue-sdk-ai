// SPDX-License-Identifier: 0BSD
#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>

#include <rex/xam/text_input.h>

namespace xam = rex::xam;

REX_TEST_CASE("Unavailable text UI cancels on a worker and quiets input", "[text_input]") {
  std::atomic<int> callbacks{0};
  std::atomic<bool> open_during_callback{false};
  std::atomic<bool> got_cancellation{false};
  const bool started = xam::ShowTextInput(
      "Join code (XXXX-XXXX)", "", 12,
      [&](std::optional<std::string> result) {
        ++callbacks;
        got_cancellation = !result.has_value();
        open_during_callback = xam::TextInputOpen();
      });
  CHECK(started);
  for (int i = 0; i < 100 && callbacks == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE(callbacks == 1);
  CHECK(got_cancellation);
  CHECK(open_during_callback);
  CHECK(xam::TextInputOpen());
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  CHECK_FALSE(xam::TextInputOpen());
  CHECK(callbacks == 1);
}

REX_TEST_CASE("A keyboard with no UI answers the default text unswapped, else the gamertag",
              "[text_input]") {
  char16_t buffer[8];
  const char16_t guest_default[] = {char16_t(0x4100), char16_t(0x4200), 0};  // "AB" big-endian
  rex::xam::FillKeyboardAnswer(buffer, 8, guest_default, "Player");
  CHECK(buffer[0] == char16_t(0x4100));
  CHECK(buffer[1] == char16_t(0x4200));
  CHECK(buffer[2] == 0);

  rex::xam::FillKeyboardAnswer(buffer, 8, {}, "Gamer");
  CHECK(buffer[0] == char16_t(0x4700));  // 'G' byte swapped for the guest
  CHECK(buffer[4] == char16_t(0x7200));
  CHECK(buffer[5] == 0);
}
