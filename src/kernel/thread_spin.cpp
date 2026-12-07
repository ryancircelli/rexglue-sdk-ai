// SPDX-License-Identifier: 0BSD
// Spin-wait detection: see thread_spin.h.
#include "kernel/thread_spin.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>

#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "kernel/categories.h"

namespace rex::kernel {

namespace {

class SpinWaitSettings final : public SettingOwner {
 public:
  SpinWaitSettings() : SettingOwner("spin_wait") {}

  REX_SETTING(bool, backoff, true,
              "Guest threads that poll back to back (NtYieldExecution, zero-timeout waits and "
              "delays) sleep a short, growing time after spin_wait.threshold polls, so a spinning "
              "thread leaves its core to the ones that have work");
  REX_SETTING(u32, threshold, 32, "Polls in a row before a spinning guest thread starts to sleep",
              Range{1, 1000000});
  REX_SETTING(u32, gap_us, 200,
              "Two polls closer together than this are one spin; a longer gap of other work ends it",
              Range{1, 1000000});
  REX_SETTING(u32, step_us, 10, "Each poll in a spin sleeps this much longer than the last",
              Range{1, 1000000});
  REX_SETTING(u32, max_us, 200, "The longest a spinning guest thread sleeps in one poll",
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

std::atomic<u64> g_polls{0}, g_backoffs{0}, g_slept_us{0}, g_kicks{0};
std::atomic<bool> g_work_sites{false};  // a manifest declared rex_guest_work_posted and it ran
PollPark g_park;
std::atomic<u64> g_last_log_ns{0};
thread_local SpinTracker t_tracker;

u64 NowNs() {
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count());
}

// Registered at load so the settings are listed before the first poll.
[[maybe_unused]] const bool g_registered = (GetSpinWaitSettings(), true);

}  // namespace

void PollPark::Park(u32 us) {
  std::unique_lock lock(mutex_);
  const u64 seen = kicks_;
  parked_.fetch_add(1, std::memory_order_relaxed);
  cv_.wait_for(lock, std::chrono::microseconds(us), [&] { return kicks_ != seen; });
  parked_.fetch_sub(1, std::memory_order_relaxed);
}

void PollPark::Kick() {
  if (parked_.load(std::memory_order_relaxed) == 0) return;
  {
    std::lock_guard lock(mutex_);
    ++kicks_;
  }
  cv_.notify_one();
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

void NoteGuestPoll() {
  auto& s = GetSpinWaitSettings();
  if (!s.backoff.Get()) return;
  SpinTracker::Config c;
  c.gap_ns = s.gap_us.Get() * 1000u;
  c.threshold = s.threshold.Get();
  c.step_us = s.step_us.Get();
  c.max_sleep_us = s.max_us.Get();
  g_polls.fetch_add(1, std::memory_order_relaxed);
  const u32 us = t_tracker.OnPoll(NowNs(), c);
  if (us) {
    g_backoffs.fetch_add(1, std::memory_order_relaxed);
    g_slept_us.fetch_add(us, std::memory_order_relaxed);
    // Without a declared work site nothing can kick, so keep the plain (precise) sleep.
    if (g_work_sites.load(std::memory_order_relaxed)) {
      g_park.Park(us);
    } else {
      rex::platform::SleepFor(std::chrono::microseconds(us));
    }
    const u64 after = NowNs();
    u64 last = g_last_log_ns.load(std::memory_order_relaxed);
    if (after - last > 30'000'000'000ull && g_last_log_ns.compare_exchange_strong(last, after)) {
      REXKRNL_INFO("[spin] {} polls, {} backoffs, {} ms slept, {} work kicks", g_polls.load(),
                   g_backoffs.load(), g_slept_us.load() / 1000, g_kicks.load());
    }
    t_tracker.OnReturn(after);
  } else {
    t_tracker.OnReturn(NowNs());
  }
}

}  // namespace rex::kernel

// Manifest hook targets ([[midasm_hook]] name = "..."), declared by codegen at file scope, so they
// live outside any namespace. Both are generic; the package names the guest addresses.

/** The hooked instruction is a poll: a spin loop retried (e.g. a job taken and put back unrun). */
REX_API void rex_guest_poll() {
  if (rex::kernel::GetSpinWaitSettings().guest_hooks.Get()) rex::kernel::NoteGuestPoll();
}

/** The hooked instruction published new work (e.g. a job pushed by its producer): wake one parked poller. */
REX_API void rex_guest_work_posted() {
  using namespace rex::kernel;
  if (!GetSpinWaitSettings().guest_hooks.Get()) return;
  if (!g_work_sites.load(std::memory_order_relaxed)) g_work_sites.store(true, std::memory_order_relaxed);
  if (g_park.parked()) {
    g_kicks.fetch_add(1, std::memory_order_relaxed);
    g_park.Kick();
  }
}
