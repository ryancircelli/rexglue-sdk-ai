/**
 * @file        tests/unit/base/posix_wait_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#endif

#include <rex/platform/thread.h>
#include <rex/platform/sync.h>

using namespace std::chrono_literals;
using rex::platform::Event;
using rex::platform::Mutant;
using rex::platform::Semaphore;
using rex::platform::Thread;
using rex::platform::WaitHandle;
using rex::platform::WaitResult;

namespace {

using Clock = std::chrono::steady_clock;

struct ThreadUsage {
  long voluntary_switches = 0;
  std::chrono::microseconds cpu{0};
};

ThreadUsage CurrentThreadUsage() {
#if defined(__linux__)
  rusage usage{};
  getrusage(RUSAGE_THREAD, &usage);
  const auto micros = [](const timeval& t) {
    return std::chrono::seconds(t.tv_sec) + std::chrono::microseconds(t.tv_usec);
  };
  return {usage.ru_nvcsw, std::chrono::duration_cast<std::chrono::microseconds>(
                              micros(usage.ru_utime) + micros(usage.ru_stime))};
#else
  return {};
#endif
}

template <typename Predicate>
bool WaitUntil(Predicate ready, std::chrono::milliseconds limit = 5s) {
  constexpr int kYields = 256;
  const auto deadline = Clock::now() + limit;
  for (int attempt = 0; !ready(); ++attempt) {
    if (Clock::now() >= deadline) {
      return false;
    }
    if (attempt < kYields) {
      std::this_thread::yield();
    } else {
      std::this_thread::sleep_for(100us);
    }
  }
  return true;
}

}  // namespace

REX_TEST_CASE("A multi wait on a plain thread sleeps until an event is set", "[base][posix_wait]") {
  auto first = Event::CreateManualResetEvent(false);
  auto second = Event::CreateManualResetEvent(false);
  ThreadUsage spent;
  std::thread waiter([&] {
    WaitHandle* handles[2] = {first.get(), second.get()};
    const ThreadUsage before = CurrentThreadUsage();
    const auto result = rex::platform::WaitAny(handles, 2, false);
    const ThreadUsage after = CurrentThreadUsage();
    spent.voluntary_switches = after.voluntary_switches - before.voluntary_switches;
    REQUIRE(result.first == WaitResult::kSuccess);
    REQUIRE(result.second == 1);
  });
  std::this_thread::sleep_for(500ms);
  second->Set();
  waiter.join();
#if defined(__linux__)
  REQUIRE(spent.voluntary_switches < 10);
#endif
}

REX_TEST_CASE("An alertable multi wait on a plain thread uses no CPU while idle",
              "[base][posix_wait]") {
  auto first = Event::CreateManualResetEvent(false);
  auto second = Event::CreateManualResetEvent(false);
  ThreadUsage spent;
  std::thread waiter([&] {
    WaitHandle* handles[2] = {first.get(), second.get()};
    const ThreadUsage before = CurrentThreadUsage();
    const auto result = rex::platform::WaitAny(handles, 2, true);
    const ThreadUsage after = CurrentThreadUsage();
    spent.cpu = after.cpu - before.cpu;
    spent.voluntary_switches = after.voluntary_switches - before.voluntary_switches;
    REQUIRE(result.first == WaitResult::kSuccess);
  });
  std::this_thread::sleep_for(500ms);
  first->Set();
  waiter.join();
#if defined(__linux__)
  REQUIRE(spent.cpu < 50ms);
  REQUIRE(spent.voluntary_switches < 10);
#endif
}

REX_TEST_CASE("A wait all ends only after both events are set", "[base][posix_wait]") {
  for (const bool first_then_second : {true, false}) {
    auto first = Event::CreateManualResetEvent(false);
    auto second = Event::CreateManualResetEvent(false);
    WaitHandle* handles[2] = {first.get(), second.get()};
    (first_then_second ? first : second)->Set();
    REQUIRE(rex::platform::WaitAll(handles, 2, false, 50ms) == WaitResult::kTimeout);
    (first_then_second ? second : first)->Set();
    REQUIRE(rex::platform::WaitAll(handles, 2, false, 1s) == WaitResult::kSuccess);
  }
}

REX_TEST_CASE("A wait any reports the index of an event set before the wait began",
              "[base][posix_wait]") {
  auto first = Event::CreateManualResetEvent(false);
  auto second = Event::CreateManualResetEvent(false);
  auto third = Event::CreateAutoResetEvent(false);
  third->Set();
  WaitHandle* handles[3] = {first.get(), second.get(), third.get()};
  const auto result = rex::platform::WaitAny(handles, 3, false, 1s);
  REQUIRE(result.first == WaitResult::kSuccess);
  REQUIRE(result.second == 2);
  REQUIRE(rex::platform::WaitAny(handles, 3, false, 20ms).first == WaitResult::kTimeout);
}

REX_TEST_CASE("A timed multi wait ends at its deadline", "[base][posix_wait]") {
  auto first = Event::CreateManualResetEvent(false);
  auto second = Event::CreateManualResetEvent(false);
  WaitHandle* handles[2] = {first.get(), second.get()};
  for (const bool alertable : {false, true}) {
    const auto start = Clock::now();
    const auto result = rex::platform::WaitAny(handles, 2, alertable, 100ms);
    const auto elapsed = Clock::now() - start;
    REQUIRE(result.first == WaitResult::kTimeout);
    REQUIRE(elapsed >= 100ms);
  }
}

REX_TEST_CASE("A timed wait never returns before its deadline", "[base][posix_wait]") {
  auto event = Event::CreateManualResetEvent(false);
  auto other = Event::CreateManualResetEvent(false);
  WaitHandle* handles[2] = {event.get(), other.get()};
  for (const auto duration : {1ms, 7ms, 16ms, 37ms}) {
    for (int round = 0; round < 10; ++round) {
      for (const bool alertable : {false, true}) {
        auto start = Clock::now();
        REQUIRE(rex::platform::Wait(event.get(), alertable, duration) == WaitResult::kTimeout);
        REQUIRE(Clock::now() - start >= duration);
        start = Clock::now();
        REQUIRE(rex::platform::WaitAny(handles, 2, alertable, duration).first ==
                WaitResult::kTimeout);
        REQUIRE(Clock::now() - start >= duration);
        start = Clock::now();
        REQUIRE(rex::platform::WaitAll(handles, 2, alertable, duration) == WaitResult::kTimeout);
        REQUIRE(Clock::now() - start >= duration);
      }
    }
  }
}

REX_TEST_CASE("A queued callback ends every alertable wait", "[base][posix_wait]") {
  auto never = Event::CreateManualResetEvent(false);
  auto other = Event::CreateManualResetEvent(false);
  auto signal = Event::CreateManualResetEvent(false);
  std::atomic<int> calls{0};
  std::atomic<int> stage{0};
  std::vector<WaitResult> results;
  std::latch started(1);
  auto thread = Thread::Create({}, [&] {
    started.count_down();
    WaitHandle* handles[2] = {never.get(), other.get()};
    stage = 1;
    results.push_back(rex::platform::Wait(never.get(), true));
    stage = 2;
    results.push_back(rex::platform::WaitAny(handles, 2, true).first);
    stage = 3;
    results.push_back(rex::platform::SignalAndWait(signal.get(), never.get(), true));
    stage = 4;
  });
  REQUIRE(thread != nullptr);
  started.wait();
  for (int expected = 1; expected <= 3; ++expected) {
    REQUIRE(WaitUntil([&] { return stage.load() == expected; }));
    std::this_thread::sleep_for(20ms);
    thread->QueueUserCallback([&] { ++calls; });
    REQUIRE(WaitUntil([&] { return stage.load() == expected + 1; }));
  }
  REQUIRE(rex::platform::Wait(thread.get(), false) == WaitResult::kSuccess);
  REQUIRE(calls.load() == 3);
  REQUIRE(results == std::vector<WaitResult>(3, WaitResult::kUserCallback));
}

REX_TEST_CASE("A callback that waits does not disturb the alertable wait that ran it",
              "[base][posix_wait]") {
  auto first = Event::CreateManualResetEvent(false);
  auto second = Event::CreateManualResetEvent(false);
  auto inner_first = Event::CreateManualResetEvent(true);
  auto inner_second = Event::CreateManualResetEvent(false);
  std::atomic<int> inner{-1};
  std::atomic<int> outer{-1};
  std::atomic<int> after{-1};
  std::atomic<bool> waiting{false};
  auto thread = Thread::Create({}, [&] {
    WaitHandle* handles[2] = {first.get(), second.get()};
    waiting = true;
    outer = static_cast<int>(rex::platform::WaitAny(handles, 2, true).first);
    after = static_cast<int>(rex::platform::WaitAny(handles, 2, true).first);
  });
  REQUIRE(thread != nullptr);
  REQUIRE(WaitUntil([&] { return waiting.load(); }));
  std::this_thread::sleep_for(20ms);
  thread->QueueUserCallback([&] {
    WaitHandle* handles[2] = {inner_first.get(), inner_second.get()};
    const auto result = rex::platform::WaitAny(handles, 2, false, 1s);
    inner = static_cast<int>(result.first) * 10 + static_cast<int>(result.second);
  });
  REQUIRE(WaitUntil([&] { return outer.load() != -1; }, 1s));
  REQUIRE(outer.load() == static_cast<int>(WaitResult::kUserCallback));
  REQUIRE(inner.load() == static_cast<int>(WaitResult::kSuccess) * 10);
  std::this_thread::sleep_for(20ms);
  second->Set();
  REQUIRE(rex::platform::Wait(thread.get(), false) == WaitResult::kSuccess);
  REQUIRE(after.load() == static_cast<int>(WaitResult::kSuccess));
}

REX_TEST_CASE("An abandoned mutant ends a multi wait with its index", "[base][posix_wait]") {
  std::unique_ptr<Mutant> mutant;
  auto thread = Thread::Create({}, [&] { mutant = Mutant::Create(true); });
  REQUIRE(thread != nullptr);
  REQUIRE(rex::platform::Wait(thread.get(), false) == WaitResult::kSuccess);
  auto event = Event::CreateManualResetEvent(false);
  WaitHandle* handles[2] = {mutant.get(), event.get()};
  const auto result = rex::platform::WaitAny(handles, 2, false, 1s);
  REQUIRE(result.first == WaitResult::kAbandoned);
  REQUIRE(result.second == 0);
}

REX_TEST_CASE("One release lets exactly one multi waiter through a semaphore",
              "[base][posix_wait]") {
  auto semaphore = Semaphore::Create(0, 10);
  auto never = Event::CreateManualResetEvent(false);
  std::atomic<int> through{0};
  std::vector<std::thread> waiters;
  waiters.reserve(2);
  for (int i = 0; i < 2; ++i) {
    waiters.emplace_back([&] {
      WaitHandle* handles[2] = {semaphore.get(), never.get()};
      if (rex::platform::WaitAny(handles, 2, false).first == WaitResult::kSuccess) {
        ++through;
      }
    });
  }
  REQUIRE(semaphore->Release(1, nullptr));
  REQUIRE(WaitUntil([&] { return through.load() == 1; }));
  WaitHandle* probe[2] = {semaphore.get(), never.get()};
  REQUIRE(rex::platform::WaitAny(probe, 2, false, 0ms).first == WaitResult::kTimeout);
  REQUIRE(semaphore->Release(1, nullptr));
  for (auto& waiter : waiters) {
    waiter.join();
  }
  REQUIRE(through.load() == 2);
}

REX_TEST_CASE("Many multi waiters lose no wakeup under contention", "[base][posix_wait]") {
  constexpr int kEvents = 4;
  constexpr int kWaiters = 8;
  constexpr int kRounds = 10000;
  std::vector<std::unique_ptr<Event>> events;
  events.reserve(kEvents);
  for (int i = 0; i < kEvents; ++i) {
    events.push_back(Event::CreateAutoResetEvent(false));
  }
  std::atomic<int> consumed{0};
  std::atomic<bool> stop{false};
  std::vector<std::thread> waiters;
  waiters.reserve(kWaiters);
  for (int i = 0; i < kWaiters; ++i) {
    waiters.emplace_back([&] {
      std::vector<WaitHandle*> handles;
      handles.reserve(events.size());
      for (auto& event : events) {
        handles.push_back(event.get());
      }
      while (!stop) {
        if (rex::platform::WaitAny(handles, false, 50ms).first == WaitResult::kSuccess) {
          ++consumed;
        }
      }
    });
  }
  bool lost = false;
  for (int round = 0; round < kRounds && !lost; ++round) {
    events[round % kEvents]->Set();
    lost = !WaitUntil([&] { return consumed.load() == round + 1; }, 5s);
  }
  stop = true;
  for (auto& waiter : waiters) {
    waiter.join();
  }
  REQUIRE_FALSE(lost);
  REQUIRE(consumed.load() == kRounds);
}

REX_TEST_CASE("A set and reset right away still releases a thread already waiting",
              "[base][posix_wait]") {
  for (const bool alertable : {false, true}) {
    auto event = Event::CreateManualResetEvent(false);
    std::atomic<int> result{-1};
    std::thread waiter([&] { result = int(rex::platform::Wait(event.get(), alertable, 5s)); });
    std::this_thread::sleep_for(50ms);  // let the waiter block
    event->Set();
    event->Reset();
    waiter.join();
    REQUIRE(result.load() == int(WaitResult::kSuccess));
  }
}

REX_TEST_CASE("An auto-reset set goes to the thread already waiting, not a later one",
              "[base][posix_wait]") {
  auto event = Event::CreateAutoResetEvent(false);
  std::atomic<int> result{-1};
  std::thread waiter([&] { result = int(rex::platform::Wait(event.get(), false, 5s)); });
  std::this_thread::sleep_for(50ms);
  event->Set();
  REQUIRE(rex::platform::Wait(event.get(), false, 0ms) == WaitResult::kTimeout);
  waiter.join();
  REQUIRE(result.load() == int(WaitResult::kSuccess));
}

// A save-point load leaves the title's old threads parked in their waits; the restored threads wait
// on the same kept objects later, so the oldest-waiter hand-off must skip the parked ones.
REX_TEST_CASE("An auto-reset set skips an older waiter that refuses grants", "[base][posix_wait]") {
  auto event = Event::CreateAutoResetEvent(false);
  std::atomic<bool> parked_waiting{false};
  auto parked = Thread::Create({}, [&] {
    parked_waiting = true;
    (void)rex::platform::Wait(event.get(), false, 10s);
  });
  REQUIRE(parked != nullptr);
  REQUIRE(WaitUntil([&] { return parked_waiting.load(); }));
  std::this_thread::sleep_for(50ms);  // queued first, as the thread a load parked
  std::atomic<int> successor{-1};
  std::thread later([&] { successor = int(rex::platform::Wait(event.get(), false, 3s)); });
  std::this_thread::sleep_for(50ms);
  REQUIRE(rex::platform::RefuseGrants(*parked));
  event->Set();
  later.join();
  CHECK(successor.load() == int(WaitResult::kSuccess));
  event->Set();  // with no grantable waiter the event stays set and the parked wait takes it
  REQUIRE(rex::platform::Wait(parked.get(), false, 12s) == WaitResult::kSuccess);
}

REX_TEST_CASE("A pulse releases every thread waiting on a manual-reset event and leaves it clear",
              "[base][posix_wait]") {
  auto event = Event::CreateManualResetEvent(false);
  std::atomic<int> released{0};
  std::vector<std::thread> waiters;
  for (int i = 0; i < 3; ++i) {
    waiters.emplace_back([&] {
      if (rex::platform::Wait(event.get(), false, 5s) == WaitResult::kSuccess) {
        ++released;
      }
    });
  }
  std::this_thread::sleep_for(50ms);
  event->Pulse();
  for (auto& waiter : waiters) {
    waiter.join();
  }
  REQUIRE(released.load() == 3);
  REQUIRE(rex::platform::Wait(event.get(), false, 0ms) == WaitResult::kTimeout);
}

REX_TEST_CASE("Signal and wait ping-pong loses no wakeup", "[base][posix_wait]") {
  auto ping = Event::CreateAutoResetEvent(false);
  auto pong = Event::CreateAutoResetEvent(false);
  constexpr int kRounds = 10000;
  std::atomic<bool> lost{false};
  std::thread partner([&] {
    if (rex::platform::Wait(ping.get(), false, 5s) != WaitResult::kSuccess) {
      lost = true;
      return;
    }
    for (int i = 1; i < kRounds && !lost; ++i) {
      if (rex::platform::SignalAndWait(pong.get(), ping.get(), false, 5s) != WaitResult::kSuccess) {
        lost = true;
      }
    }
    pong->Set();
  });
  for (int i = 0; i < kRounds && !lost; ++i) {
    if (rex::platform::SignalAndWait(ping.get(), pong.get(), i % 2 == 0, 5s) !=
        WaitResult::kSuccess) {
      lost = true;
    }
  }
  partner.join();
  REQUIRE_FALSE(lost);
}
