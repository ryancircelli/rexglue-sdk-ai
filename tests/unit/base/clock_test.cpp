/**
 * @file        tests/unit/base/clock_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/chrono.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace {

struct EarlyClockReads {
  rex::u64 tick_frequency;
  rex::u64 system_time;
  rex::u64 tick_count;

  EarlyClockReads() noexcept
      : tick_frequency(rex::Clock::GetGuestTickFrequency()),
        system_time(rex::Clock::QueryGuestSystemTime()),
        tick_count(rex::Clock::QueryGuestTickCount()) {}
};

const EarlyClockReads kEarlyReads;

}  // namespace

REX_TEST_CASE("Clock globals are constant initialized", "[base][clock]") {
  CHECK(kEarlyReads.tick_frequency == rex::Clock::GetHostTickFrequency());
  CHECK(kEarlyReads.system_time != 0);
  CHECK(kEarlyReads.tick_count < rex::Clock::GetHostTickFrequency());
}

REX_TEST_CASE("Guest system time tracks the host after the setters run", "[base][clock]") {
  const rex::u64 frequency = rex::Clock::GetGuestTickFrequency();
  const rex::u64 base = rex::Clock::GetGuestSystemTimeBase();
  rex::Clock::SetGuestTickFrequency(50000000);
  // Guest time is the base plus guest uptime: choose the base that puts guest time at host time now.
  const rex::u64 uptime = rex::Clock::QueryGuestSystemTime() - rex::Clock::GetGuestSystemTimeBase();
  rex::Clock::SetGuestSystemTimeBase(rex::Clock::QueryHostSystemTime() - uptime);
  CHECK(rex::Clock::GetGuestTickFrequency() == 50000000);
  const rex::u64 guest = rex::Clock::QueryGuestSystemTime();
  const rex::u64 host = rex::Clock::QueryHostSystemTime();
  constexpr rex::u64 kWindow = 10000000;
  CHECK(guest + kWindow > host);
  CHECK(guest < host + kWindow);
  rex::Clock::SetGuestTickFrequency(frequency);
  rex::Clock::SetGuestSystemTimeBase(base);
}

REX_TEST_CASE("Guest tick count stays monotonic per thread across ratio changes", "[base][clock]") {
  const rex::u64 frequency = rex::Clock::GetGuestTickFrequency();
  rex::Clock::SetGuestTickFrequency(50000000);
  std::atomic<bool> went_back{false};
  std::atomic<bool> stop{false};
  auto reader = [&] {
    rex::u64 last = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      const rex::u64 now = rex::Clock::QueryGuestTickCount();
      if (now < last) went_back = true;
      last = now;
    }
  };
  std::thread a(reader), b(reader);
  for (int i = 0; i < 200; ++i) {
    rex::Clock::SetGuestTimeScalar(i % 2 ? 2.0 : 1.0);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  stop = true;
  a.join();
  b.join();
  rex::Clock::SetGuestTimeScalar(1.0);
  CHECK(!went_back);

  // At scalar 1 the guest clock runs at its own frequency against host time.
  const rex::u64 g0 = rex::Clock::QueryGuestTickCount();
  const rex::u64 h0 = rex::Clock::GetHostTickCount();
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  const rex::u64 g1 = rex::Clock::QueryGuestTickCount();
  const rex::u64 h1 = rex::Clock::GetHostTickCount();
  const double rate = static_cast<double>(g1 - g0) / static_cast<double>(h1 - h0) *
                      static_cast<double>(rex::Clock::GetHostTickFrequency()) / 50000000.0;
  CHECK(rate > 0.98);
  CHECK(rate < 1.02);
  rex::Clock::SetGuestTickFrequency(frequency);
}
