// SPDX-License-Identifier: 0BSD
#include "rex_test.h"

#include "xam/xam_ui.h"

REX_TEST_CASE("A keyboard with no UI answers the default text unswapped, else the gamertag",
              "[xam][keyboard]") {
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
