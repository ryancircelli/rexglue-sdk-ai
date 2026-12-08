// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/hid/input_record_test.cpp
 * @brief       Report a Glitch input ring and its text (fork b51a8008 input_record_test).
 */

#include "rex_test.h"

#include "hid/input_record.h"

using rex::hid::InputRing;
using rex::hid::PadSample;

namespace {
PadSample S(rex::u32 ms, rex::u32 user, rex::u16 buttons) {
  return {.ms = ms, .frame = ms / 16, .user = user, .buttons = buttons};
}
}  // namespace

REX_TEST_CASE("the input ring stores changes and starts a window from the state in force",
              "[hid][glitch]") {
  InputRing ring;
  ring.Record(S(0, 0, 0));
  ring.Record(S(10, 0, 0));  // same inputs, dropped
  ring.Record(S(100, 0, 0x1000));
  ring.Record(S(5000, 0, 0));
  ring.Record(S(5000, 1, 0x2000));
  const auto w = ring.Window(6000, 2000);  // from 4000
  REQUIRE(w.size() == 3);
  CHECK((w[0].ms == 4000 && w[0].buttons == 0x1000 && w[0].user == 0));
  CHECK((w[1].ms == 5000 && w[1].user == 0 && w[1].buttons == 0));
  CHECK(ring.Window(6000, 60000).size() == 4);

  // Text round trip, ms rebased to the first sample; bad lines skipped.
  const auto back = rex::hid::SamplesFromText(rex::hid::SamplesToText(w) + "garbage\n");
  REQUIRE(back.size() == w.size());
  CHECK((back[0].ms == 0 && back[1].ms == 1000 && back[1].buttons == 0));
  CHECK((back[2].buttons == 0x2000 && back[2].user == 1));
}

REX_TEST_CASE("the input ring keeps the newest samples when it wraps", "[hid][glitch]") {
  InputRing big;
  for (rex::u32 i = 0; i < InputRing::kCapacity + 50; i++) {
    big.Record(S(i, 0, static_cast<rex::u16>(i + 1)));
  }
  const auto all = big.Window(InputRing::kCapacity + 50, 0xFFFFFFFF);
  CHECK(all.size() == InputRing::kCapacity);
  CHECK(all.back().ms == InputRing::kCapacity + 49);
}
