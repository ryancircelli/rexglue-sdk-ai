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
#include <cstdio>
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

namespace {

template <typename Body>
double NsPerOp(const char* name, int iterations, Body body) {
  const auto start = Clock::now();
  for (int i = 0; i < iterations; ++i) {
    body();
  }
  const double ns =
      double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()) /
      iterations;
  std::printf("[posix_wait bench] %-40s %8.1f ns/op\n", name, ns);
  return ns;
}

}  // namespace

// Prints uncontended costs of the paths a title hits thousands of times a second; the checks only
// guard the semantics, so the numbers never make the test flaky.
REX_TEST_CASE("Uncontended wait and signal microbenchmarks", "[base][posix_wait][bench]") {
  constexpr int kIterations = 1'000'000;
  auto manual = Event::CreateManualResetEvent(false);
  NsPerOp("Event Set+Reset (no waiters)", kIterations, [&] {
    manual->Set();
    manual->Reset();
  });
  manual->Set();
  int ok = 0;
  NsPerOp("Wait on signaled manual-reset event", kIterations,
          [&] { ok += rex::platform::Wait(manual.get(), false, 0ms) == WaitResult::kSuccess; });
  REQUIRE(ok == kIterations);
  auto autoreset = Event::CreateAutoResetEvent(false);
  ok = 0;
  NsPerOp("Set+Wait on auto-reset event", kIterations, [&] {
    autoreset->Set();
    ok += rex::platform::Wait(autoreset.get(), false, 0ms) == WaitResult::kSuccess;
  });
  REQUIRE(ok == kIterations);
  REQUIRE(rex::platform::Wait(autoreset.get(), false, 0ms) == WaitResult::kTimeout);
  auto semaphore = Semaphore::Create(0, 1000);
  ok = 0;
  NsPerOp("Semaphore Release+Wait", kIterations, [&] {
    semaphore->Release(1, nullptr);
    ok += rex::platform::Wait(semaphore.get(), false, 0ms) == WaitResult::kSuccess;
  });
  REQUIRE(ok == kIterations);
  auto idle = Event::CreateManualResetEvent(false);
  ok = 0;
  NsPerOp("Wait timeout 0 on unsignaled event", kIterations,
          [&] { ok += rex::platform::Wait(idle.get(), false, 0ms) == WaitResult::kTimeout; });
  REQUIRE(ok == kIterations);
  auto a = Event::CreateManualResetEvent(false);
  auto b = Event::CreateManualResetEvent(false);
  auto c = Event::CreateManualResetEvent(true);
  auto d = Event::CreateManualResetEvent(false);
  WaitHandle* handles[4] = {a.get(), b.get(), c.get(), d.get()};
  ok = 0;
  NsPerOp("4-object WaitAny (third signaled)", kIterations, [&] {
    const auto result = rex::platform::WaitAny(handles, 4, false, 0ms);
    ok += result.first == WaitResult::kSuccess && result.second == 2;
  });
  REQUIRE(ok == kIterations);
  ok = 0;
  NsPerOp("alertable 4-object WaitAny (third signaled)", kIterations, [&] {
    const auto result = rex::platform::WaitAny(handles, 4, true, 0ms);
    ok += result.first == WaitResult::kSuccess && result.second == 2;
  });
  REQUIRE(ok == kIterations);
  c->Reset();
  ok = 0;
  NsPerOp("4-object WaitAny timeout 0 (none signaled)", kIterations, [&] {
    ok += rex::platform::WaitAny(handles, 4, false, 0ms).first == WaitResult::kTimeout;
  });
  REQUIRE(ok == kIterations);
}

REX_TEST_CASE("Waits with more than the inline handle count still work", "[base][posix_wait]") {
  std::vector<std::unique_ptr<Event>> events;
  std::vector<WaitHandle*> handles;
  for (int i = 0; i < 40; ++i) {
    events.push_back(Event::CreateManualResetEvent(false));
    handles.push_back(events.back().get());
  }
  handles.push_back(handles[3]);  // a duplicate must not deadlock the lock ordering
  REQUIRE(rex::platform::WaitAny(handles.data(), handles.size(), false, 0ms).first ==
          WaitResult::kTimeout);
  events[37]->Set();
  const auto any = rex::platform::WaitAny(handles.data(), handles.size(), false, 0ms);
  REQUIRE(any.first == WaitResult::kSuccess);
  REQUIRE(any.second == 37);
  REQUIRE(rex::platform::WaitAll(handles.data(), handles.size(), false, 0ms) ==
          WaitResult::kTimeout);
  for (auto& event : events) {
    event->Set();
  }
  REQUIRE(rex::platform::WaitAll(handles.data(), handles.size(), false, 0ms) ==
          WaitResult::kSuccess);
}

REX_TEST_CASE("A pending user callback beats an already signaled alertable wait",
              "[base][posix_wait]") {
  auto event = Event::CreateManualResetEvent(true);
  std::atomic<int> ran{0};
  auto thread = Thread::Create({}, [&] {
    Thread::GetCallingThread()->QueueUserCallback([&] { ++ran; });
    REQUIRE(rex::platform::Wait(event.get(), true, 0ms) == WaitResult::kUserCallback);
    REQUIRE(ran.load() == 1);
    REQUIRE(rex::platform::Wait(event.get(), true, 0ms) == WaitResult::kSuccess);
  });
  REQUIRE(thread != nullptr);
  REQUIRE(rex::platform::Wait(thread.get(), false, 10s) == WaitResult::kSuccess);
}

// Every queued callback and every released token must be seen exactly once, with no lost wake and
// no timeout, however the alertable waiters interleave with the producer.
REX_TEST_CASE("Alertable waiters lose no callback or signal under a wake race",
              "[base][posix_wait][stress]") {
  constexpr int kWaiters = 4;
  constexpr int kRounds = 3000;
  auto semaphore = Semaphore::Create(0, kRounds * 2);
  auto auto_event = Event::CreateAutoResetEvent(false);
  auto idle1 = Event::CreateManualResetEvent(false);
  auto idle2 = Event::CreateManualResetEvent(false);
  std::atomic<int> tokens{0};
  std::atomic<int> events_taken{0};
  std::atomic<int> callbacks{0};
  std::atomic<int> failures{0};
  std::atomic<bool> done{false};
  std::vector<std::unique_ptr<Thread>> threads;
  for (int i = 0; i < kWaiters; ++i) {
    threads.push_back(Thread::Create({}, [&] {
      WaitHandle* handles[4] = {idle1.get(), semaphore.get(), auto_event.get(), idle2.get()};
      while (!done.load()) {
        const auto result = rex::platform::WaitAny(handles, 4, true, 5s);
        if (result.first == WaitResult::kSuccess && result.second == 1) {
          ++tokens;
        } else if (result.first == WaitResult::kSuccess && result.second == 2) {
          ++events_taken;
        } else if (result.first != WaitResult::kUserCallback) {
          if (!done.load()) {
            ++failures;
          }
        }
      }
    }));
    REQUIRE(threads.back() != nullptr);
  }
  for (int round = 0; round < kRounds; ++round) {
    switch (round % 3) {
      case 0:
        semaphore->Release(1, nullptr);
        REQUIRE(WaitUntil([&] { return tokens.load() == round / 3 + 1; }));
        break;
      case 1:
        auto_event->Set();
        REQUIRE(WaitUntil([&] { return events_taken.load() == round / 3 + 1; }));
        break;
      default:
        threads[round % kWaiters]->QueueUserCallback([&] { ++callbacks; });
        REQUIRE(WaitUntil([&] { return callbacks.load() == round / 3 + 1; }));
        break;
    }
  }
  done = true;
  for (auto& thread : threads) {
    thread->QueueUserCallback([] {});  // wakes a waiter still blocked in its wait
  }
  for (auto& thread : threads) {
    REQUIRE(rex::platform::Wait(thread.get(), false, 10s) == WaitResult::kSuccess);
  }
  REQUIRE(failures.load() == 0);
  REQUIRE(tokens.load() == kRounds / 3);
  REQUIRE(events_taken.load() == kRounds / 3);
  REQUIRE(callbacks.load() == kRounds / 3);
}
