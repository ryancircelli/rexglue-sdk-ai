// SPDX-License-Identifier: 0BSD
// Spin-wait detector state machine (no clocks, no sleeps).
#include "rex_test.h"

#include "kernel/thread_spin.h"

#include <chrono>
#include <latch>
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

REX_TEST_CASE("A post between a guest retry and its park prevents sleeping", "[kernel][thread_spin]") {
  using namespace std::chrono;
  rex::kernel::PollPark park;
  const auto seen = park.generation();
  park.Kick();  // the producer posts before any waiter enters the OS
  REQUIRE(park.generation() != seen);
  const auto start = steady_clock::now();
  park.Park(500000, seen);
  CHECK(steady_clock::now() - start < milliseconds(100));
}

REX_TEST_CASE("One post releases every waiter using the previous generation", "[kernel][thread_spin]") {
  using namespace std::chrono;
  rex::kernel::PollPark park;
  const auto seen = park.generation();
  std::latch ready(2);
  auto wait = [&] {
    ready.count_down();
    park.Park(500000, seen);
  };
  std::thread first(wait);
  std::thread second(wait);
  ready.wait();
  std::this_thread::sleep_for(milliseconds(10));
  const auto start = steady_clock::now();
  park.Kick();
  first.join();
  second.join();
  CHECK(steady_clock::now() - start < milliseconds(250));
}

REX_TEST_CASE("rex_guest_acquire_fence resolves, links, and pairs with release",
              "[kernel][thread_spin]") {
  // Verify the built-in [[midasm_hook]] symbol resolves and links with C++ linkage.
  void (*hook)() = &rex_guest_acquire_fence;
  REQUIRE(hook != nullptr);

  std::atomic<int> payload{0};
  std::atomic<int> published{0};
  std::thread producer([&] {
    payload.store(42, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    published.store(1, std::memory_order_relaxed);
  });
  while (published.load(std::memory_order_relaxed) == 0) {
    std::this_thread::yield();
  }
  hook();
  CHECK(payload.load(std::memory_order_relaxed) == 42);
  producer.join();
}
