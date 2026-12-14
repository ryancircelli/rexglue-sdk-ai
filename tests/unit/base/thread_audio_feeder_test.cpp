// SPDX-License-Identifier: 0BSD
// Audio feeder tracking and HoldForAudioFeeders unit tests.

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <rex/thread_audio.h>

namespace {

using namespace std::chrono_literals;
using rex::thread::AudioHoldResult;

template <typename Body>
struct FeederThread {
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::thread t;

  explicit FeederThread(Body body) {
    t = std::thread([this, body = std::move(body)] {
      rex::thread::NoteAudioFeeder();
      ready.store(true, std::memory_order_release);
      body(stop);
      rex::thread::ReleaseAudioFeeder();
    });
    while (!ready.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(1ms);
    }
  }

  ~FeederThread() {
    stop.store(true, std::memory_order_release);
    if (t.joinable()) {
      t.join();
    }
  }
};

template <typename Body>
FeederThread(Body) -> FeederThread<Body>;

}  // namespace

#if defined(__APPLE__)

REX_TEST_CASE("HoldForAudioFeeders returns immediately when no feeders exist",
              "[thread_audio][audio]") {
  const AudioHoldResult r = rex::thread::HoldForAudioFeeders(20000);
  CHECK(r.held_us == 0);
  CHECK(r.stalled == 0);
  CHECK_FALSE(r.expired);
}

REX_TEST_CASE("Feeder inside GuestWaitScope takes zero-hold fast path", "[thread_audio][audio]") {
  FeederThread f([](std::atomic<bool>& stop) {
    rex::thread::GuestWaitScope in_wait;
    while (!stop.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(1ms);
    }
  });
  constexpr auto kSettle = std::chrono::milliseconds(5);
  std::this_thread::sleep_for(kSettle);
  const AudioHoldResult r = rex::thread::HoldForAudioFeeders(20000);
  CHECK(r.stalled == 0);
  CHECK_FALSE(r.expired);
  CHECK(r.held_us == 0);
}

REX_TEST_CASE("Feeder sleeping or blocked outside GuestWaitScope is never held",
              "[thread_audio][audio]") {
  std::mutex block_mutex;
  std::condition_variable block_cv;
  bool release = false;
  FeederThread f([&](std::atomic<bool>&) {
    std::unique_lock lock(block_mutex);
    block_cv.wait(lock, [&] { return release; });
  });
  constexpr auto kSettle = std::chrono::milliseconds(5);
  std::this_thread::sleep_for(kSettle);
  const AudioHoldResult r = rex::thread::HoldForAudioFeeders(8000);
  {
    std::lock_guard lock(block_mutex);
    release = true;
  }
  block_cv.notify_all();
  CHECK_FALSE(r.expired);
  CHECK(r.stalled == 0);
  CHECK(r.held_us == 0);
}

REX_TEST_CASE("Runnable feeder entering GuestWaitScope releases immediately without hitting cap",
              "[thread_audio][audio]") {
  FeederThread f([](std::atomic<bool>& stop) {
    const auto spin_end = std::chrono::steady_clock::now() + 2ms;
    volatile uint64_t spin = 0;
    while (std::chrono::steady_clock::now() < spin_end) {
      spin = spin + 1;
    }
    rex::thread::GuestWaitScope in_wait;
    while (!stop.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(1ms);
    }
  });
  const AudioHoldResult r = rex::thread::HoldForAudioFeeders(4000);
  CHECK_FALSE(r.expired);
  CHECK(r.stalled == 0);
}

REX_TEST_CASE("Continuously running feeder takes zero-hold steady-state fast path",
              "[thread_audio][audio]") {
  FeederThread f([](std::atomic<bool>& stop) {
    volatile uint64_t spin = 0;
    while (!stop.load(std::memory_order_acquire)) {
      spin = spin + 1;
    }
  });
  constexpr auto kSettle = std::chrono::milliseconds(5);
  std::this_thread::sleep_for(kSettle);
  // First call establishes baseline CPU progress for the newly registered feeder.
  const AudioHoldResult first = rex::thread::HoldForAudioFeeders(4000);
  CHECK_FALSE(first.expired);
  // Allow one host accounting tick, then verify steady-state check does not sleep or depress.
  std::this_thread::sleep_for(6ms);
  const AudioHoldResult steady = rex::thread::HoldForAudioFeeders(4000);
  CHECK_FALSE(steady.expired);
  CHECK(steady.stalled == 0);
  CHECK(steady.held_us == 0);
}

REX_TEST_CASE("Rapidly polling feeder cycling GuestWaitScope never hits hold cap",
              "[thread_audio][audio]") {
  FeederThread f([](std::atomic<bool>& stop) {
    volatile uint64_t spin = 0;
    while (!stop.load(std::memory_order_acquire)) {
      {
        rex::thread::GuestWaitScope poll_wait;
      }
      for (int i = 0; i < 64; ++i) {
        spin = spin + 1;
      }
    }
  });
  constexpr auto kSettle = std::chrono::milliseconds(5);
  std::this_thread::sleep_for(kSettle);
  for (int i = 0; i < 10; ++i) {
    const AudioHoldResult r = rex::thread::HoldForAudioFeeders(4000);
    CHECK_FALSE(r.expired);
    CHECK(r.stalled == 0);
    CHECK(r.held_us < 2000);
  }
}

REX_TEST_CASE("HoldForAudioFeeders honors stop predicate immediately", "[thread_audio][audio]") {
  FeederThread f([](std::atomic<bool>& stop) {
    volatile uint64_t spin = 0;
    while (!stop.load(std::memory_order_acquire)) {
      spin = spin + 1;
    }
  });
  constexpr auto kSettle = std::chrono::milliseconds(5);
  std::this_thread::sleep_for(kSettle);
  std::atomic<bool> abort_hold{true};
  auto check_stop = [](void* ctx) -> bool {
    return static_cast<std::atomic<bool>*>(ctx)->load(std::memory_order_acquire);
  };
  const AudioHoldResult r = rex::thread::HoldForAudioFeeders(50000, check_stop, &abort_hold);
  CHECK_FALSE(r.expired);
  CHECK(r.held_us == 0);
}

REX_TEST_CASE("Released and exited feeders are cleaned up automatically", "[thread_audio][audio]") {
  const size_t before = rex::thread::AudioFeederCount();
  {
    FeederThread f([](std::atomic<bool>& stop) {
      while (!stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
    });
    CHECK(rex::thread::AudioFeederCount() == before + 1);
  }
  CHECK(rex::thread::AudioFeederCount() == before);

  // Also verify cleanup via thread_local destructor without explicit ReleaseAudioFeeder().
  std::thread([] { rex::thread::NoteAudioFeeder(); }).join();
  CHECK(rex::thread::AudioFeederCount() == before);
}

#endif

REX_TEST_CASE("GuestWaitScope on non-feeder thread is a safe no-op", "[thread_audio][audio]") {
  const size_t before = rex::thread::AudioFeederCount();
  {
    rex::thread::GuestWaitScope scope;
  }
  CHECK(rex::thread::AudioFeederCount() == before);
}

REX_TEST_CASE("Audio dispatch thread flag is per thread and resettable", "[thread_audio][audio]") {
  CHECK_FALSE(rex::thread::OnAudioDispatchThread());
  bool seen_on = false;
  bool seen_off = true;
  std::thread([&] {
    rex::thread::SetAudioDispatchThread(true);
    seen_on = rex::thread::OnAudioDispatchThread();
    rex::thread::SetAudioDispatchThread(false);
    seen_off = rex::thread::OnAudioDispatchThread();
  }).join();
  CHECK(seen_on);
  CHECK_FALSE(seen_off);
  CHECK_FALSE(rex::thread::OnAudioDispatchThread());
}
