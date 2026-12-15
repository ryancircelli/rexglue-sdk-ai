// SPDX-License-Identifier: 0BSD
// Spin-wait detection: see thread_spin.h.
#include "kernel/thread_spin.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>

#include <rex/game_info.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_runtime.h>
#include <rex/launch_request.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/thread_audio.h>

#include "kernel/categories.h"

#if defined(__APPLE__) && __has_include(<os/os_sync_wait_on_address.h>)
#include <os/os_sync_wait_on_address.h>
#define REX_POLL_ADDRESS_WAIT 1
#endif

namespace rex::kernel {

namespace {

class SpinWaitSettings final : public SettingOwner {
 public:
  SpinWaitSettings() : SettingOwner("spin_wait") {}

  REX_SETTING(bool, backoff, true,
              "Guest threads that poll back to back (NtYieldExecution, zero-timeout waits and "
              "delays) sleep a short, growing time after spin_wait.threshold polls, so a spinning "
              "thread leaves its core to the ones that have work");
  REX_SETTING(u32, threshold, 12, "Polls in a row before a spinning guest thread starts to sleep",
              Range{1, 1000000});
  REX_SETTING(u32, gap_us, 200,
              "Two polls closer together than this are one spin; a longer gap of other work ends it",
              Range{1, 1000000});
  REX_SETTING(u32, step_us, 10, "Each poll in a spin sleeps this much longer than the last",
              Range{1, 1000000});
  REX_SETTING(u32, max_us, 500, "The longest a spinning guest thread sleeps in one poll",
              Range{1, 1000000});
  REX_SETTING(bool, guest_hooks, true,
              "Honour the game's declared poll and work-posted sites (manifest hooks rex_guest_poll and "
              "rex_guest_work_posted); off makes both no-ops, for A/B runs on one build");
};

SpinWaitSettings& GetSpinWaitSettings() {
  static SpinWaitSettings& settings = [] -> SpinWaitSettings& {
    static SpinWaitSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "spin_wait settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

struct ThreadPollState {
  SpinTracker tracker;
  u64 last_generation = 0;
  bool has_generation = false;
};

std::atomic<u64> g_polls{0}, g_backoffs{0}, g_slept_us{0}, g_kicks{0}, g_wakes{0};
PollPark g_park;
std::atomic<u64> g_last_log_ns{0};
thread_local ThreadPollState t_poll;

u64 NowNs() {
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count());
}

// Registered at load so the settings are listed before the first poll.
[[maybe_unused]] const bool g_registered = (GetSpinWaitSettings(), true);

}  // namespace

namespace {
constexpr u64 kPollWaiterBit = 1;
constexpr u64 kPollGenerationStep = 2;
}  // namespace

u64 PollPark::generation() const {
  static_assert(std::atomic_ref<u64>::is_always_lock_free);
  return std::atomic_ref<u64>(const_cast<u64&>(generation_)).load(std::memory_order_seq_cst) &
         ~kPollWaiterBit;
}

void PollPark::Park(u32 us, u64 seen) {
  seen &= ~kPollWaiterBit;
#if defined(REX_POLL_ADDRESS_WAIT)
  if (__builtin_available(macOS 14.4, iOS 17.4, *)) {
    auto gen = std::atomic_ref<u64>(generation_);
    const u64 parked = seen | kPollWaiterBit;
    u64 cur = seen;
    // Mark waiter presence in bit 0 of generation_ before entering the kernel wait. Kick() clears
    // bit 0 atomically as it advances bits 1..63, so no persistent waiter count can leak if a
    // Mach-suspended thread is abandoned by save-state load, and Kick() skips __ulock_wake when
    // no waiter has parked on the current generation.
    if (!gen.compare_exchange_strong(cur, parked, std::memory_order_seq_cst,
                                     std::memory_order_seq_cst)) {
      if (cur != parked) {
        return;  // Kick() already advanced past `seen`.
      }
    }
    os_sync_wait_on_address_with_timeout(&generation_, parked, sizeof(generation_),
                                         OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME,
                                         u64{us} * 1000);
    return;
  }
#endif
  // Keep stop and work latency bounded on hosts without a timed address wait.
  if (generation() == seen) {
    rex::platform::SleepFor(std::chrono::microseconds(std::min(us, 1000u)));
  }
}

bool PollPark::Kick() {
  auto gen = std::atomic_ref<u64>(generation_);
  u64 cur = gen.load(std::memory_order_relaxed);
  u64 next = 0;
  do {
    next = (cur & ~kPollWaiterBit) + kPollGenerationStep;
  } while (!gen.compare_exchange_weak(cur, next, std::memory_order_seq_cst,
                                      std::memory_order_relaxed));
  const bool had_waiters = (cur & kPollWaiterBit) != 0;
#if defined(REX_POLL_ADDRESS_WAIT)
  if (had_waiters) {
    if (__builtin_available(macOS 14.4, iOS 17.4, *)) {
      os_sync_wake_by_address_all(&generation_, sizeof(generation_), OS_SYNC_WAKE_BY_ADDRESS_NONE);
    }
  }
#endif
  return had_waiters;
}

void WakeGuestPolls() {
  g_kicks.fetch_add(1, std::memory_order_relaxed);
  if (g_park.Kick()) {
    g_wakes.fetch_add(1, std::memory_order_relaxed);
  }
}

u32 SpinTracker::OnPoll(u64 now_ns, const Config& c) {
  if (last_end_ns == 0 || now_ns < last_end_ns || now_ns - last_end_ns > c.gap_ns) {
    run = 1;
    return 0;
  }
  if (run < 0xFFFFFFFFu) ++run;
  if (run <= c.threshold) return 0;
  const u64 sleep = u64{run - c.threshold} * c.step_us;
  return static_cast<u32>(std::min<u64>(sleep, c.max_sleep_us));
}

static void NotePoll() {
  auto& s = GetSpinWaitSettings();
  if (!s.backoff.Get()) return;
  SpinTracker::Config c;
  c.gap_ns = s.gap_us.Get() * 1000u;
  c.threshold = s.threshold.Get();
  c.step_us = s.step_us.Get();
  c.max_sleep_us = s.max_us.Get();
  g_polls.fetch_add(1, std::memory_order_relaxed);
  const u64 now = NowNs();
  const u32 us = t_poll.tracker.OnPoll(now, c);
  if (us) {
    const u64 seen = t_poll.has_generation ? t_poll.last_generation : g_park.generation();
    g_backoffs.fetch_add(1, std::memory_order_relaxed);
    g_slept_us.fetch_add(us, std::memory_order_relaxed);
    {
      rex::thread::GuestWaitScope in_wait;
      g_park.Park(us, seen);
    }
    t_poll.last_generation = g_park.generation();
    t_poll.has_generation = true;
    const u64 after = NowNs();
    u64 last = g_last_log_ns.load(std::memory_order_relaxed);
    if (after - last > 30'000'000'000ull && g_last_log_ns.compare_exchange_strong(last, after)) {
      REXKRNL_INFO("[spin] {} polls, {} backoffs, {} ms slept, {} work kicks ({} wakes)",
                   g_polls.load(), g_backoffs.load(), g_slept_us.load() / 1000, g_kicks.load(),
                   g_wakes.load());
    }
    t_poll.tracker.OnReturn(after);
  } else {
    if (t_poll.tracker.run >= c.threshold) {
      t_poll.last_generation = g_park.generation();
      t_poll.has_generation = true;
    } else {
      t_poll.has_generation = false;
    }
    t_poll.tracker.OnReturn(now);
  }
}

void NoteGuestPoll() {
  NotePoll();
}

void ResetThreadSpinState() {
  t_poll = ThreadPollState{};
}

}  // namespace rex::kernel

// Manifest hooks are called with no arguments and return no result. The save-state unwinder can
// complete a suspended poll call by resuming the guest at the instruction after the call.
void rex_guest_poll() {
  using namespace rex::kernel;
  KernelThread::CheckStop();
  if (GetSpinWaitSettings().guest_hooks.Get()) {
    NotePoll();
    KernelThread::CheckStop();
  }
}

void rex_guest_work_posted() {
  using namespace rex::kernel;
  if (!GetSpinWaitSettings().guest_hooks.Get()) return;
  WakeGuestPolls();
}

void rex_guest_acquire_fence() {
  std::atomic_thread_fence(std::memory_order_acquire);
}

void rex_guest_check_relaunch() {
  if (!rex::ConsumeRelaunch()) return;
  rex::LaunchRequest fallback{};
  fallback.path = rex::Game().executable.empty() ? "game:\\default.xex" : rex::Game().executable;
  rex::RequestLaunch(rex::IncomingLaunch().value_or(std::move(fallback)));
  rex::kernel::GetCurrent().GetTitleExit().TerminateTitle();
}
