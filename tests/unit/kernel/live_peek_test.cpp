// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/kernel/live_peek_test.cpp
 * @brief       The live "peek" command reads guest memory for a test runner.
 */
#include "rex_test.h"

#include <cstring>

#include <rex/kernel/live_control.h>
#include <rex/kernel/title_runtime.h>

#include "kernel/title_fixture.h"
#include "kernel/title_state.h"

using namespace rex;

REX_TEST_CASE("peek refuses a bad request", "[kernel][live]") {
  CHECK(kernel::LiveControlCommand("peek", "") == "error usage: peek HEXADDR [N]");
  CHECK(kernel::LiveControlCommand("peek", "zz") == "error usage: peek HEXADDR [N]");
  CHECK(kernel::LiveControlCommand("peek", "1000 300") == "error usage: peek HEXADDR [N]");
  CHECK(kernel::LiveControlCommand("peek", "fffffffe 4") == "error usage: peek HEXADDR [N]");
}

REX_TEST_CASE("peek reads guest bytes in memory order and refuses unmapped pages", "[kernel][live]") {
  test::LoadedTitle title;
  REQUIRE(kernel::TitleState::GetActive() == &title.runtime);
  kernel::GuestAddressSpace& memory = *kernel::StateOf(title.runtime).GetAddressSpace();
  const u32 address = memory.SystemHeapAlloc(0x1000);
  REQUIRE(address != 0);
  const u8 bytes[] = {0x12, 0x34, 0xab, 0xcd, 0x00};
  std::memcpy(memory.TranslateVirtual<u8*>(address), bytes, sizeof(bytes));
  CHECK(kernel::LiveControlCommand("peek", std::format("{:x}", address)) == "ok 1234abcd");
  CHECK(kernel::LiveControlCommand("peek", std::format("{:x} 5", address)) == "ok 1234abcd00");
  CHECK(kernel::LiveControlCommand("peek", "10 4") == "error not mapped");
}
