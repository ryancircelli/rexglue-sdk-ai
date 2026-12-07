// SPDX-License-Identifier: 0BSD
// Spin-wait detector state machine (no clocks, no sleeps).
#include "rex_test.h"

#include "kernel/thread_spin.h"

#include <chrono>
#include <thread>

using rex::kernel::SpinTracker;

namespace {
SpinTracker::Config Cfg() {
  SpinTracker::Config c;
  c.gap_ns = 200000;
  c.threshold = 4;
  c.step_us = 10;
  c.max_sleep_us = 50;
  return c;
}
}  // namespace

REX_TEST_CASE("Back to back polls start sleeping after the threshold and grow to the cap",
              "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  rex::u64 now = 1000000;
  rex::u32 sleeps[10];
  for (int i = 0; i < 10; ++i) {
    sleeps[i] = t.OnPoll(now, c);
    now += 2000 + rex::u64{sleeps[i]} * 1000;  // 2 us of other work, plus our own sleep
    t.OnReturn(now);
  }
  CHECK(sleeps[0] == 0);
  CHECK(sleeps[3] == 0);
  CHECK(sleeps[4] == 10);
  CHECK(sleeps[5] == 20);
  CHECK(sleeps[8] == 50);
  CHECK(sleeps[9] == 50);
}

REX_TEST_CASE("A gap of other work ends the spin", "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  rex::u64 now = 1000000;
  for (int i = 0; i < 8; ++i) {
    t.OnPoll(now, c);
    now += 1000;
    t.OnReturn(now);
  }
  CHECK(t.run == 8);
  now += 500000;
  CHECK(t.OnPoll(now, c) == 0);
  CHECK(t.run == 1);
}

REX_TEST_CASE("Polls separated by real work never back off", "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  rex::u64 now = 1000000;
  for (int i = 0; i < 100; ++i) {
    CHECK(t.OnPoll(now, c) == 0);
    t.OnReturn(now);
    now += 300000;
  }
}

REX_TEST_CASE("The first poll and a clock that steps back are not spins", "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  CHECK(t.OnPoll(5000, c) == 0);
  t.OnReturn(5000);
  CHECK(t.OnPoll(4000, c) == 0);
  CHECK(t.run == 1);
}

REX_TEST_CASE("A kick ends a park early; with no kick the park times out", "[kernel][thread_spin]") {
  using clock = std::chrono::steady_clock;
  rex::kernel::PollPark park;
  park.Kick();  // nobody parked: no effect on the next park
  auto t0 = clock::now();
  park.Park(2000);
  CHECK(clock::now() - t0 >= std::chrono::microseconds(1900));

  std::thread parked([&] { park.Park(2'000'000); });
  while (park.parked() == 0) std::this_thread::yield();
  t0 = clock::now();
  park.Kick();
  parked.join();
  CHECK(clock::now() - t0 < std::chrono::milliseconds(500));
  CHECK(park.parked() == 0);
}
