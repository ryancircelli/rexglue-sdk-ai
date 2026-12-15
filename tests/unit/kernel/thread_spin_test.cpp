// SPDX-License-Identifier: 0BSD
// Spin-wait detector state machine (no clocks, no sleeps).
#include "rex_test.h"

#include "base/app_harness.h"
#include "kernel/kernel_fixture.h"
#include "kernel/thread_spin.h"

#include <rex/kernel/mods.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/launch_request.h>
#include <rex/settings_registry.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <latch>
#include <thread>
#include <vector>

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
  CHECK(park.Kick());
  first.join();
  second.join();
  CHECK(steady_clock::now() - start < milliseconds(250));
}

REX_TEST_CASE("Kick skips wake syscalls when no waiter is parked", "[kernel][thread_spin]") {
  rex::kernel::PollPark park;
  const auto g0 = park.generation();
  CHECK_FALSE(park.Kick());
  const auto g1 = park.generation();
  CHECK(g1 != g0);
  CHECK_FALSE(park.Kick());
  CHECK(park.generation() != g1);
}

REX_TEST_CASE("Concurrent PollPark stress test has zero lost wakeups", "[kernel][thread_spin]") {
  using namespace std::chrono;
  rex::kernel::PollPark park;
  constexpr int kWaiterCount = 4;
  constexpr int kRounds = 400;
  std::atomic<int> work_seq{0};
  std::atomic<int> completed_waiters{0};
  std::atomic<bool> stop{false};
  std::atomic<int64_t> max_wake_ms{0};

  std::vector<std::thread> waiters;
  waiters.reserve(kWaiterCount);
  for (int w = 0; w < kWaiterCount; ++w) {
    waiters.emplace_back([&] {
      int observed = 0;
      while (!stop.load(std::memory_order_acquire)) {
        const auto seen = park.generation();
        const int cur = work_seq.load(std::memory_order_acquire);
        if (cur != observed) {
          observed = cur;
          completed_waiters.fetch_add(1, std::memory_order_release);
          continue;
        }
        if (stop.load(std::memory_order_acquire)) break;
        const auto t0 = steady_clock::now();
        // Long timeout (500 ms): any lost wakeup immediately trips the latency check.
        park.Park(500000, seen);
        const auto dt = duration_cast<milliseconds>(steady_clock::now() - t0).count();
        int64_t prev = max_wake_ms.load(std::memory_order_relaxed);
        while (dt > prev && !max_wake_ms.compare_exchange_weak(prev, dt)) {}
      }
    });
  }

  for (int r = 1; r <= kRounds; ++r) {
    completed_waiters.store(0, std::memory_order_release);
    work_seq.store(r, std::memory_order_release);
    park.Kick();
    const auto deadline = steady_clock::now() + milliseconds(200);
    while (completed_waiters.load(std::memory_order_acquire) < kWaiterCount &&
           steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    REQUIRE(completed_waiters.load(std::memory_order_acquire) == kWaiterCount);
  }

  stop.store(true, std::memory_order_release);
  park.Kick();
  for (auto& t : waiters) t.join();
  CHECK(max_wake_ms.load(std::memory_order_relaxed) < 200);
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

REX_TEST_CASE("Deferred relaunch queue and runtime.relaunch command work",
              "[kernel][thread_spin][mods]") {
  // Drain any stale flag, verify rex_guest_check_relaunch is a safe no-op when unqueued.
  (void)rex::ConsumeRelaunch();
  void (*check_hook)() = &rex_guest_check_relaunch;
  REQUIRE(check_hook != nullptr);
  check_hook();
  CHECK_FALSE(rex::ConsumeRelaunch());

  rex::QueueRelaunch();
  CHECK(rex::ConsumeRelaunch());
  CHECK_FALSE(rex::ConsumeRelaunch());

  rex::test::RunInInit([] {
    rex::kernel::RuntimeSettings rs;
    const bool registered = static_cast<bool>(REX_SETTINGS().Register(rs));
    REQUIRE(REX_SETTINGS().Run("runtime.relaunch", ""));
    CHECK(rex::ConsumeRelaunch());
    if (registered) REX_SETTINGS().Unregister(rs);
  });
}

REX_TEST_CASE("TryReplaceGuestAsset inspects big-endian guest headers and dumps stock assets",
              "[kernel][thread_spin][mods]") {
  // Null/zero guards
  auto empty = rex::mods::TryReplaceGuestAsset(nullptr, 0);
  CHECK(empty.relative == nullptr);
  CHECK_FALSE(empty.replaced);

  // Synthetic guest memory buffer: header at 0x10, name at 0x40, payload at 0x80.
  std::vector<uint8_t> mem(256, 0);
  const char* rel = "scripts/test.gsc";
  std::memcpy(mem.data() + 0x40, rel, std::strlen(rel) + 1);
  const char payload[] = "GSC_DATA";
  std::memcpy(mem.data() + 0x80, payload, sizeof(payload) - 1);

  auto write_be32 = [&](uint32_t off, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(mem.data() + off, &v, 4);
  };
  write_be32(0x10, 0x40);                         // name_ptr
  write_be32(0x14, sizeof(payload) - 1);          // size
  write_be32(0x18, 0x80);                         // data_ptr

  const auto dump_dir =
      std::filesystem::temp_directory_path() / "rex_mod_asset_dump_unit_test";
  std::error_code ec;
  std::filesystem::remove_all(dump_dir, ec);
  setenv("REX_MOD_ASSET_DUMP", dump_dir.c_str(), 1);

  const auto info = rex::mods::TryReplaceGuestAsset(mem.data(), 0x10);
  unsetenv("REX_MOD_ASSET_DUMP");

  REQUIRE(info.relative != nullptr);
  CHECK(std::string_view(info.relative) == rel);
  CHECK(info.data_addr == 0x80);
  CHECK(info.size == sizeof(payload) - 1);
  CHECK_FALSE(info.replaced);

  const auto dumped = dump_dir / rel;
  REQUIRE(std::filesystem::exists(dumped));
  std::ifstream in(dumped, std::ios::binary);
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(content == "GSC_DATA");
  std::filesystem::remove_all(dump_dir, ec);
}

namespace {

struct SpinSettingsGuard {
  std::string orig_backoff;
  std::string orig_threshold;
  std::string orig_gap;
  std::string orig_step;
  std::string orig_max;

  static std::string ReadText(std::string_view key) {
    auto found = REX_SETTINGS().Find(key);
    return found ? (*found)->GetText() : std::string{};
  }

  SpinSettingsGuard(bool backoff, rex::u32 threshold, rex::u32 gap_us, rex::u32 step_us,
                    rex::u32 max_us)
      : orig_backoff(ReadText("spin_wait.backoff")),
        orig_threshold(ReadText("spin_wait.threshold")),
        orig_gap(ReadText("spin_wait.gap_us")),
        orig_step(ReadText("spin_wait.step_us")),
        orig_max(ReadText("spin_wait.max_us")) {
    REQUIRE(REX_SETTINGS().SetText("spin_wait.backoff", backoff ? "true" : "false"));
    REQUIRE(REX_SETTINGS().SetText("spin_wait.threshold", std::to_string(threshold)));
    REQUIRE(REX_SETTINGS().SetText("spin_wait.gap_us", std::to_string(gap_us)));
    REQUIRE(REX_SETTINGS().SetText("spin_wait.step_us", std::to_string(step_us)));
    REQUIRE(REX_SETTINGS().SetText("spin_wait.max_us", std::to_string(max_us)));
  }

  ~SpinSettingsGuard() {
    if (!orig_backoff.empty()) (void)REX_SETTINGS().SetText("spin_wait.backoff", orig_backoff);
    if (!orig_threshold.empty()) (void)REX_SETTINGS().SetText("spin_wait.threshold", orig_threshold);
    if (!orig_gap.empty()) (void)REX_SETTINGS().SetText("spin_wait.gap_us", orig_gap);
    if (!orig_step.empty()) (void)REX_SETTINGS().SetText("spin_wait.step_us", orig_step);
    if (!orig_max.empty()) (void)REX_SETTINGS().SetText("spin_wait.max_us", orig_max);
  }
};

}  // namespace

REX_TEST_CASE("Spinning NtYieldExecution worker backs off and cuts yield rate sharply",
              "[kernel][thread_spin]") {
  using namespace std::chrono;
  using rex::test::Caller;
  using rex::test::KernelFixture;

  KernelFixture fixture;
  rex::u64 unthrottled = 0;
  rex::u64 throttled = 0;

  fixture.RunOnGuestThread([&](Caller& c) {
    {
      SpinSettingsGuard off(false, 8, 200, 20, 500);
      rex::kernel::ResetThreadSpinState();
      const auto deadline = steady_clock::now() + milliseconds(25);
      while (steady_clock::now() < deadline) {
        c.Kernel("NtYieldExecution");
        ++unthrottled;
      }
    }
    {
      SpinSettingsGuard on(true, 8, 200, 20, 500);
      rex::kernel::ResetThreadSpinState();
      const auto deadline = steady_clock::now() + milliseconds(25);
      while (steady_clock::now() < deadline) {
        c.Kernel("NtYieldExecution");
        ++throttled;
      }
    }
  });

  INFO("unthrottled=" << unthrottled << " throttled=" << throttled);
  CHECK(unthrottled > throttled * 10);
  CHECK(throttled < 500);
}

REX_TEST_CASE("Occasional NtYieldExecution separated by real work pays zero backoff delay",
              "[kernel][thread_spin]") {
  using namespace std::chrono;
  using rex::test::Caller;
  using rex::test::KernelFixture;

  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    // Huge 10-50 ms backoff penalty if the detector falsely classifies this thread as spinning.
    SpinSettingsGuard guard(true, 4, 200, 10000, 50000);
    rex::kernel::ResetThreadSpinState();
    for (int i = 0; i < 10; ++i) {
      std::this_thread::sleep_for(milliseconds(1));
      const auto t0 = steady_clock::now();
      c.Kernel("NtYieldExecution");
      const auto dt = duration_cast<microseconds>(steady_clock::now() - t0).count();
      INFO("iter=" << i << " dt_us=" << dt);
      CHECK(dt < 5000);
    }
  });
}

REX_TEST_CASE(
    "Backed-off NtYieldExecution worker wakes promptly on KeSetEvent, KeReleaseSemaphore, "
    "KePulseEvent, and NtReleaseMutant",
    "[kernel][thread_spin]") {
  using namespace std::chrono;
  using rex::test::Caller;
  using rex::test::KernelFixture;

  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    // Long 500 ms sleep cap: any missed wakeup from kernel sync signals fails the < 100 ms check.
    SpinSettingsGuard guard(true, 4, 500, 50000, 500000);

    const rex::u32 ev = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {ev, 0, 0});
    const rex::u32 sem = c.Alloc(0x18);
    c.Kernel("KeInitializeSemaphore", {sem, 0, 16});
    const rex::u32 mutant_handle_out = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateMutant", {mutant_handle_out, 0, 1}) == 0);
    const rex::u32 mutant_handle = c.Load32(mutant_handle_out);

    auto run_wake_check = [&](const char* label, auto signal_fn) {
      INFO("sync_signal=" << label);
      auto yields = std::make_shared<std::atomic<int>>(0);
      auto work_ready = std::make_shared<std::atomic<bool>>(false);
      auto worker_done = std::make_shared<std::atomic<bool>>(false);

      const rex::u32 worker = c.Spawn([yields, work_ready, worker_done](Caller& o) {
        rex::kernel::ResetThreadSpinState();
        while (!work_ready->load(std::memory_order_acquire)) {
          yields->fetch_add(1, std::memory_order_release);
          o.Kernel("NtYieldExecution");
        }
        worker_done->store(true, std::memory_order_release);
      });

      // Wait until the worker crosses the threshold (4) and enters the long park.
      const auto wait_park_deadline = steady_clock::now() + milliseconds(200);
      while (yields->load(std::memory_order_acquire) < 6 &&
             steady_clock::now() < wait_park_deadline) {
        std::this_thread::sleep_for(microseconds(200));
      }
      REQUIRE(yields->load(std::memory_order_acquire) >= 5);
      std::this_thread::sleep_for(milliseconds(10));

      const auto t0 = steady_clock::now();
      work_ready->store(true, std::memory_order_release);
      signal_fn();

      const auto wake_deadline = steady_clock::now() + milliseconds(200);
      while (!worker_done->load(std::memory_order_acquire) && steady_clock::now() < wake_deadline) {
        std::this_thread::yield();
      }
      const auto wake_ms = duration_cast<milliseconds>(steady_clock::now() - t0).count();
      INFO("wake_ms=" << wake_ms);
      CHECK(worker_done->load(std::memory_order_acquire));
      CHECK(wake_ms < 100);

      CHECK(c.Kernel("NtWaitForSingleObjectEx", {worker, 1, 0, c.AllocQuad(-50000000)}) == 0);
      c.Kernel("NtClose", {worker});
    };

    run_wake_check("KeSetEvent", [&] { c.Kernel("KeSetEvent", {ev, 0, 0}); });
    run_wake_check("KeReleaseSemaphore", [&] { c.Kernel("KeReleaseSemaphore", {sem, 0, 1, 0}); });
    run_wake_check("KePulseEvent", [&] { c.Kernel("KePulseEvent", {ev, 0, 0}); });
    run_wake_check("NtReleaseMutant", [&] {
      CHECK(c.Kernel("NtReleaseMutant", {mutant_handle, 0}) == 0);
    });

    c.Kernel("NtClose", {mutant_handle});
  });
}

REX_TEST_CASE("Backed-off NtYieldExecution worker wakes on short sleep cap without sync signal",
              "[kernel][thread_spin]") {
  using namespace std::chrono;
  using rex::test::Caller;
  using rex::test::KernelFixture;

  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    SpinSettingsGuard guard(true, 4, 200, 50, 250);
    auto yields = std::make_shared<std::atomic<int>>(0);
    auto work_ready = std::make_shared<std::atomic<bool>>(false);
    auto worker_done = std::make_shared<std::atomic<bool>>(false);

    const rex::u32 worker = c.Spawn([yields, work_ready, worker_done](Caller& o) {
      rex::kernel::ResetThreadSpinState();
      while (!work_ready->load(std::memory_order_acquire)) {
        yields->fetch_add(1, std::memory_order_release);
        o.Kernel("NtYieldExecution");
      }
      worker_done->store(true, std::memory_order_release);
    });

    const auto wait_deadline = steady_clock::now() + milliseconds(200);
    while (yields->load(std::memory_order_acquire) < 10 && steady_clock::now() < wait_deadline) {
      std::this_thread::sleep_for(microseconds(200));
    }
    REQUIRE(yields->load(std::memory_order_acquire) >= 10);

    const auto t0 = steady_clock::now();
    work_ready->store(true, std::memory_order_release);
    // No kernel sync signal: worker must still wake promptly when the 250 us cap expires.
    const auto wake_deadline = steady_clock::now() + milliseconds(200);
    while (!worker_done->load(std::memory_order_acquire) && steady_clock::now() < wake_deadline) {
      std::this_thread::yield();
    }
    const auto wake_ms = duration_cast<milliseconds>(steady_clock::now() - t0).count();
    INFO("cap_wake_ms=" << wake_ms);
    CHECK(worker_done->load(std::memory_order_acquire));
    CHECK(wake_ms < 50);

    CHECK(c.Kernel("NtWaitForSingleObjectEx", {worker, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {worker});
  });
}

namespace {
// A handle to a new event; type 0 is a notification (manual-reset) event, 1 a synchronization one.
rex::u32 NewEvent(rex::test::Caller& c, rex::u32 type, rex::u32 initial_state) {
  const rex::u32 out = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateEvent", {out, 0, type, initial_state}) == 0);
  return c.Load32(out);
}

// How many waits on `handle` finish in 25 ms, with the spin-wait backoff off and then on.
std::pair<rex::u64, rex::u64> WaitRate(rex::test::Caller& c, rex::u32 handle) {
  using namespace std::chrono;
  rex::u64 rate[2] = {};
  for (int on = 0; on < 2; ++on) {
    SpinSettingsGuard guard(on != 0, 8, 200, 20, 500);
    rex::kernel::ResetThreadSpinState();
    const auto deadline = steady_clock::now() + milliseconds(25);
    while (steady_clock::now() < deadline) {
      REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, 0}) == 0);
      ++rate[on];
    }
  }
  return {rate[0], rate[1]};
}
}  // namespace

REX_TEST_CASE("Spinning wait on an already-set manual-reset event backs off",
              "[kernel][thread_spin]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    // A worker pool that re-waits on a set "work posted" event while it finds no work.
    const rex::u32 ev = NewEvent(c, 0, 1);
    const auto [unthrottled, throttled] = WaitRate(c, ev);
    INFO("unthrottled=" << unthrottled << " throttled=" << throttled);
    CHECK(unthrottled > throttled * 10);
    CHECK(throttled < 500);
    // The same loop through the WaitAny fast path.
    const rex::u32 handles = c.Alloc(4);
    c.Store32(handles, ev);
    rex::u64 any = 0;
    {
      SpinSettingsGuard on(true, 8, 200, 20, 500);
      rex::kernel::ResetThreadSpinState();
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(25);
      while (std::chrono::steady_clock::now() < deadline) {
        REQUIRE(c.Kernel("NtWaitForMultipleObjectsEx", {1, handles, 1, 1, 0, 0}) == 0);
        ++any;
      }
    }
    INFO("wait_any=" << any);
    CHECK(any < 500);
    c.Kernel("NtClose", {ev});
  });
}

REX_TEST_CASE("Waits that consume a signal never back off", "[kernel][thread_spin]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    // Every wait takes one count, so each one is real work handed over, not a poll.
    const rex::u32 out = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateSemaphore", {out, 0, 0x7FFFFFFF, 0x7FFFFFFF}) == 0);
    const rex::u32 sem = c.Load32(out);
    const auto [unthrottled, throttled] = WaitRate(c, sem);
    INFO("unthrottled=" << unthrottled << " throttled=" << throttled);
    CHECK(throttled * 2 > unthrottled);
    c.Kernel("NtClose", {sem});
  });
}

REX_TEST_CASE("An occasional wait on a set manual-reset event pays zero backoff delay",
              "[kernel][thread_spin]") {
  using namespace std::chrono;
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    // 10-50 ms penalty if a thread doing real work between waits were taken for a spinner.
    SpinSettingsGuard guard(true, 4, 200, 10000, 50000);
    rex::kernel::ResetThreadSpinState();
    const rex::u32 ev = NewEvent(c, 0, 1);
    for (int i = 0; i < 10; ++i) {
      std::this_thread::sleep_for(milliseconds(1));
      const auto t0 = steady_clock::now();
      REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {ev, 1, 0, 0}) == 0);
      const auto dt = duration_cast<microseconds>(steady_clock::now() - t0).count();
      INFO("iter=" << i << " dt_us=" << dt);
      CHECK(dt < 5000);
    }
    c.Kernel("NtClose", {ev});
  });
}

REX_TEST_CASE("A worker backed off on a set manual-reset event wakes at once on NtSetEvent",
              "[kernel][thread_spin]") {
  using namespace std::chrono;
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    // 500 ms sleep cap: a missed wake fails the 100 ms check.
    SpinSettingsGuard guard(true, 4, 500, 50000, 500000);
    const rex::u32 ev = NewEvent(c, 0, 1);
    auto waits = std::make_shared<std::atomic<int>>(0);
    auto work_ready = std::make_shared<std::atomic<bool>>(false);
    auto done = std::make_shared<std::atomic<bool>>(false);
    const rex::u32 worker = c.Spawn([ev, waits, work_ready, done](rex::test::Caller& o) {
      rex::kernel::ResetThreadSpinState();
      while (!work_ready->load(std::memory_order_acquire)) {
        waits->fetch_add(1, std::memory_order_release);
        o.Kernel("NtWaitForSingleObjectEx", {ev, 1, 0, 0});
      }
      done->store(true, std::memory_order_release);
    });
    const auto park_deadline = steady_clock::now() + milliseconds(200);
    while (waits->load(std::memory_order_acquire) < 6 && steady_clock::now() < park_deadline) {
      std::this_thread::sleep_for(microseconds(200));
    }
    REQUIRE(waits->load(std::memory_order_acquire) >= 5);
    std::this_thread::sleep_for(milliseconds(10));

    const auto t0 = steady_clock::now();
    work_ready->store(true, std::memory_order_release);
    c.Kernel("NtSetEvent", {ev, 0});
    const auto deadline = steady_clock::now() + milliseconds(200);
    while (!done->load(std::memory_order_acquire) && steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    const auto wake_ms = duration_cast<milliseconds>(steady_clock::now() - t0).count();
    INFO("wake_ms=" << wake_ms);
    CHECK(done->load(std::memory_order_acquire));
    CHECK(wake_ms < 100);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {worker, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {worker});
    c.Kernel("NtClose", {ev});
  });
}
