/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <cmath>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <limits>
#include <mutex>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/platform.h>
#include <rex/settings_registry.h>

#include "base/core_settings.h"

#if REX_ARCH_ARM64 && REX_COMPILER_MSVC
#include <intrin.h>
#endif

namespace rex {

ClockSettings& GetClockSettings() {
  static ClockSettings& settings = [] -> ClockSettings& {
    static ClockSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "clock settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

Result<void> ClockSettings::LogStatus() {
  const auto host_ms = Clock::QueryHostUptimeMillis();
  REXLOG_INFO("[clock] guest_s={:.3f} host_s={:.3f} scalar={} guest_hz={} frame_lock={}",
              static_cast<f64>(Clock::QueryGuestTickCount()) /
                  static_cast<f64>(Clock::GetGuestTickFrequency()),
              static_cast<f64>(host_ms) / 1000.0, Clock::GetGuestTimeScalar(),
              Clock::GetGuestTickFrequency(), Clock::IsFrameLocked());
  return Ok();
}

bool Clock::IsNoScaling() {
  return GetClockSettings().no_scaling.Get();
}

namespace {

constexpr u64 kFileTimeTicksPerSecond = 10000000;

f64 g_guest_time_scalar = 1.0;
constinit u64 g_guest_tick_frequency = 0;
constinit u64 g_guest_system_time_base = 0;
constinit std::pair<u64, u64> g_guest_tick_ratio{1, 1};

u64 g_last_guest_tick_count = 0;
constinit u64 g_last_host_tick_count = 0;
std::mutex g_tick_mutex;

// Frame lock (clock.frame_lock_hz): guest = base + min(elapsed since the last frame, step), or after
// a stall base + step + (elapsed - stall). OnGuestFrame moves base to max(base + step, guest now),
// so the clock never goes back. All under g_tick_mutex.
struct FrameLock {
  u64 step = 0;   // guest ticks per frame, 0 = off
  u64 stall = 0;  // guest ticks
  u64 host = 0;   // host tick count of the last frame
  u64 base = 0;   // guest ticks at the last frame
  std::atomic<u64> stalls{0};
  bool init = false;
};
FrameLock g_frame_lock;

// Lock-free guest tick reads. Every guest mftb is a QueryGuestTickCount, and job-system threads
// read it in tight loops, so a mutex here made them queue on each other (BO2 4p: ~13% of each
// job worker). Outside frame lock, guest ticks are a pure function of host time:
// guest = guest_base + (host - host_base) * num / den. Writers (under g_tick_mutex) republish the
// bases with a sequence count; readers retry on the locked path if a write is in flight.
// seq 0 = not published yet (the locked path publishes on its first call).
struct FastClock {
  std::atomic<u32> seq{0};
  std::atomic<u64> host_base{0}, guest_base{0}, num{1}, den{1};
};
FastClock g_fast;

/** Finishes every earlier instruction before a later one starts. ARM64 may run a later load ahead
 * of a host tick read, or a host tick read ahead of an earlier store. x86 keeps that order. */
void FinishEarlierInstructions() {
#if REX_ARCH_ARM64
#if REX_COMPILER_MSVC
  __isb(_ARM64_BARRIER_SY);
#else
  __asm__ volatile("isb");
#endif
#endif
}

void InitFrameLockLocked(u64 host_tick_count);

u64 GuestTicksAtLocked(u64 host_tick_count) {
  const u64 host_base = g_fast.host_base.load(std::memory_order_relaxed);
  const u64 since = host_tick_count > host_base ? host_tick_count - host_base : 0;
  return g_fast.guest_base.load(std::memory_order_relaxed) +
         mul_div(since, g_guest_tick_ratio.first, g_guest_tick_ratio.second);
}

// Bases move to (host, guest) with the current ratio. Not in frame lock mode (reads stay locked).
void PublishLocked(u64 host_tick_count, u64 guest_tick_count) {
  InitFrameLockLocked(host_tick_count);
  if (g_frame_lock.step) {
    return;
  }
  const u32 seq = g_fast.seq.load(std::memory_order_relaxed);
  g_fast.seq.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  g_fast.host_base.store(host_tick_count, std::memory_order_relaxed);
  g_fast.guest_base.store(guest_tick_count, std::memory_order_relaxed);
  g_fast.num.store(g_guest_tick_ratio.first, std::memory_order_relaxed);
  g_fast.den.store(g_guest_tick_ratio.second, std::memory_order_relaxed);
  g_fast.seq.store(seq + 2, std::memory_order_release);
}

bool FastGuestTicks(u64* out) {
  const u32 seq = g_fast.seq.load(std::memory_order_acquire);
  if (seq == 0 || (seq & 1)) {
    return false;
  }
  const u64 host_base = g_fast.host_base.load(std::memory_order_relaxed);
  const u64 guest_base = g_fast.guest_base.load(std::memory_order_relaxed);
  const u64 num = g_fast.num.load(std::memory_order_relaxed);
  const u64 den = g_fast.den.load(std::memory_order_relaxed);
  const u64 host_tick_count = Clock::GetHostTickCount();
  FinishEarlierInstructions();
  std::atomic_thread_fence(std::memory_order_acquire);
  if (g_fast.seq.load(std::memory_order_relaxed) != seq) {
    return false;
  }
  *out = guest_base + (host_tick_count > host_base ? mul_div(host_tick_count - host_base, num, den) : 0);
  return true;
}

u64 GuestTickFrequencyLocked();

void InitFrameLockLocked(u64 host_tick_count) {
  if (g_frame_lock.init) {
    return;
  }
  g_frame_lock.init = true;
  const f64 hz = GetClockSettings().frame_lock_hz.Get();
  if (hz > 0.0) {
    const f64 freq = static_cast<f64>(GuestTickFrequencyLocked());
    g_frame_lock.step = std::max<u64>(1, static_cast<u64>(freq / hz));
    g_frame_lock.stall = static_cast<u64>(
        freq * std::max(1, GetClockSettings().frame_lock_stall_ms.Get()) / 1000.0);
    g_frame_lock.host = host_tick_count;
    g_frame_lock.base = g_last_guest_tick_count;
  }
}

u64 GuestSystemTimeBaseLocked() {
  if (g_guest_system_time_base == 0) {
    g_guest_system_time_base = Clock::QueryHostSystemTime();
  }
  return g_guest_system_time_base;
}

u64 GuestTickFrequencyLocked() {
  return g_guest_tick_frequency ? g_guest_tick_frequency : Clock::GetHostTickFrequency();
}

void RecomputeGuestTickRatioLocked() {
  auto frac = std::make_pair(GuestTickFrequencyLocked(), Clock::GetHostTickFrequency());
  if (g_guest_time_scalar > 1.0) {
    frac.first *= static_cast<u64>(g_guest_time_scalar * 10.0);
    frac.second *= 10;
  } else {
    frac.first *= 10;
    frac.second *= static_cast<u64>(10.0 / g_guest_time_scalar);
  }
  reduce_fraction(frac);
  g_guest_tick_ratio = frac;
}

std::unique_lock<std::mutex> LockAndUpdateGuestClock() {
  std::unique_lock lock(g_tick_mutex);
  const u64 host_tick_count = Clock::GetHostTickCount();
  g_last_host_tick_count = host_tick_count;
  InitFrameLockLocked(host_tick_count);
  if (g_frame_lock.step) [[unlikely]] {
    const u64 since = host_tick_count > g_frame_lock.host ? host_tick_count - g_frame_lock.host : 0;
    const u64 elapsed = mul_div(since, g_guest_tick_ratio.first, g_guest_tick_ratio.second);
    const u64 locked = elapsed <= g_frame_lock.stall
                           ? std::min(elapsed, g_frame_lock.step)
                           : g_frame_lock.step + (elapsed - g_frame_lock.stall);
    g_last_guest_tick_count = std::max(g_last_guest_tick_count, g_frame_lock.base + locked);
    return lock;
  }
  if (g_fast.seq.load(std::memory_order_relaxed) == 0) {
    PublishLocked(host_tick_count, g_last_guest_tick_count);
  }
  g_last_guest_tick_count = std::max(g_last_guest_tick_count, GuestTicksAtLocked(host_tick_count));
  return lock;
}

// Ratio change: the clock so far ran at the old ratio, so the bases move to now. The host sample is
// taken after seq goes odd: a reader that still got the old bases read its host time before this
// sample, so its value is not ahead of the new base (reads never go back across the change).
template <typename F>
void ChangeRatioLocked(F&& change) {
  if (g_fast.seq.load(std::memory_order_relaxed) == 0 || g_frame_lock.step) {
    change();
    RecomputeGuestTickRatioLocked();
    return;
  }
  const u32 seq = g_fast.seq.load(std::memory_order_relaxed);
  g_fast.seq.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  FinishEarlierInstructions();
  const u64 host_tick_count = Clock::GetHostTickCount();
  g_last_guest_tick_count = std::max(g_last_guest_tick_count, GuestTicksAtLocked(host_tick_count));
  g_last_host_tick_count = host_tick_count;
  change();
  RecomputeGuestTickRatioLocked();
  g_fast.host_base.store(host_tick_count, std::memory_order_relaxed);
  g_fast.guest_base.store(g_last_guest_tick_count, std::memory_order_relaxed);
  g_fast.num.store(g_guest_tick_ratio.first, std::memory_order_relaxed);
  g_fast.den.store(g_guest_tick_ratio.second, std::memory_order_relaxed);
  g_fast.seq.store(seq + 2, std::memory_order_release);
}

u64 GuestSystemTimeOffsetLocked() {
  u64 numerator = kFileTimeTicksPerSecond;
  u64 denominator = GuestTickFrequencyLocked();
  reduce_fraction(numerator, denominator);
  return mul_div(g_last_guest_tick_count, numerator, denominator);
}

u64 QueryGuestSystemTimeOffset() {
  if (GetClockSettings().no_scaling.Get()) {
    const u64 host_system_time = Clock::QueryHostSystemTime();
    std::lock_guard<std::mutex> lock(g_tick_mutex);
    return host_system_time - GuestSystemTimeBaseLocked();
  }

  const auto lock = LockAndUpdateGuestClock();
  return GuestSystemTimeOffsetLocked();
}
}  // namespace

f64 Clock::GetGuestTimeScalar() {
  std::lock_guard<std::mutex> lock(g_tick_mutex);
  return g_guest_time_scalar;
}

void Clock::SetGuestTimeScalar(f64 scalar) {
  if (GetClockSettings().no_scaling.Get()) {
    return;
  }

  std::lock_guard<std::mutex> lock(g_tick_mutex);
  ChangeRatioLocked([&] { g_guest_time_scalar = scalar; });
}

std::pair<u64, u64> Clock::GetGuestTickRatio() {
  std::lock_guard<std::mutex> lock(g_tick_mutex);
  return g_guest_tick_ratio;
}

u64 Clock::GetGuestTickFrequency() {
  std::lock_guard<std::mutex> lock(g_tick_mutex);
  return GuestTickFrequencyLocked();
}

void Clock::SetGuestTickFrequency(u64 frequency) {
  std::lock_guard<std::mutex> lock(g_tick_mutex);
  ChangeRatioLocked([&] { g_guest_tick_frequency = frequency; });
}

u64 Clock::GetGuestSystemTimeBase() {
  std::lock_guard<std::mutex> lock(g_tick_mutex);
  return GuestSystemTimeBaseLocked();
}

void Clock::SetGuestSystemTimeBase(u64 time_base) {
  std::lock_guard<std::mutex> lock(g_tick_mutex);
  g_guest_system_time_base = time_base;
}

void Clock::RestoreGuestClock(u64 guest_tick_count, u64 time_base) {
  const u64 host_tick_count = GetHostTickCount();
  std::lock_guard<std::mutex> lock(g_tick_mutex);
  g_guest_system_time_base = time_base;
  g_last_guest_tick_count = guest_tick_count;
  g_last_host_tick_count = host_tick_count;
  g_frame_lock.host = host_tick_count;
  g_frame_lock.base = guest_tick_count;
  if (g_fast.seq.load(std::memory_order_relaxed) != 0) {
    PublishLocked(host_tick_count, guest_tick_count);
  }
}

u64 Clock::QueryGuestTickCount() {
  if (GetClockSettings().no_scaling.Get()) {
    const u64 host_tick_count = GetHostTickCount();
    std::lock_guard<std::mutex> lock(g_tick_mutex);
    return mul_div(host_tick_count, g_guest_tick_ratio.first, g_guest_tick_ratio.second);
  }

  u64 ticks;
  if (FastGuestTicks(&ticks)) {
    return ticks;
  }
  const auto lock = LockAndUpdateGuestClock();
  return g_last_guest_tick_count;
}

u64 Clock::QueryGuestSystemTime() {
  if (GetClockSettings().no_scaling.Get()) {
    return Clock::QueryHostSystemTime();
  }

  const auto lock = LockAndUpdateGuestClock();
  return GuestSystemTimeBaseLocked() + GuestSystemTimeOffsetLocked();
}

u32 Clock::GetGuestUptimeMillis() {
  return static_cast<u32>(
      std::min<u64>(QueryGuestSystemTimeOffset() / 10000, std::numeric_limits<u32>::max()));
}

void Clock::SetGuestSystemTime(u64 system_time) {
  if (GetClockSettings().no_scaling.Get()) {
    return;
  }

  const auto lock = LockAndUpdateGuestClock();
  g_guest_system_time_base = system_time - GuestSystemTimeOffsetLocked();
}

void Clock::OnGuestFrame() {
  const auto lock = LockAndUpdateGuestClock();
  if (!g_frame_lock.step) {
    return;
  }
  const u64 elapsed = g_last_guest_tick_count - g_frame_lock.base;
  if (elapsed > g_frame_lock.step) {
    g_frame_lock.stalls.fetch_add(1, std::memory_order_relaxed);
  }
  g_frame_lock.base += std::max(g_frame_lock.step, elapsed);
  g_frame_lock.host = g_last_host_tick_count;
}

bool Clock::IsFrameLocked() {
  return GetClockSettings().frame_lock_hz.Get() > 0.0;
}

u64 Clock::GetFrameLockStalls() {
  return g_frame_lock.stalls.load(std::memory_order_relaxed);
}

namespace {
// Guest clocks run `scalar` times host time, so a guest wait of d lasts d / scalar on the host. Rounded away from zero
// so a real wait never becomes a spin.
f64 HostLength(f64 guest_length, f64 scalar) {
  const f64 v = guest_length / scalar;
  return v < 0 ? std::floor(v) : std::ceil(v);
}
}  // namespace

u32 Clock::ScaleGuestDurationMillis(u32 guest_ms) {
  if (GetClockSettings().no_scaling.Get()) {
    return guest_ms;
  }

  constexpr u64 kMax = std::numeric_limits<u32>::max();

  if (guest_ms >= kMax) {
    return kMax;
  } else if (!guest_ms) {
    return 0;
  }
  u64 scaled_ms = static_cast<u64>(HostLength(static_cast<f64>(guest_ms), GetGuestTimeScalar()));
  return static_cast<u32>(std::min(scaled_ms, kMax));
}

i64 Clock::ScaleGuestDurationFileTime(i64 guest_file_time) {
  if (GetClockSettings().no_scaling.Get()) {
    return guest_file_time;
  }

  if (!guest_file_time) {
    return 0;
  } else if (guest_file_time > 0) {
    const auto lock = LockAndUpdateGuestClock();
    const u64 guest_time = GuestSystemTimeBaseLocked() + GuestSystemTimeOffsetLocked();
    i64 relative_time = guest_file_time - static_cast<i64>(guest_time);
    i64 scaled_time = static_cast<i64>(HostLength(static_cast<f64>(relative_time), g_guest_time_scalar));
    return static_cast<i64>(guest_time) + scaled_time;
  } else {
    const i64 scaled_file_time =
        static_cast<i64>(HostLength(static_cast<f64>(guest_file_time), GetGuestTimeScalar()));
    return scaled_file_time;
  }
}

void Clock::ScaleGuestDurationTimeval(i32* tv_sec, i32* tv_usec) {
  if (GetClockSettings().no_scaling.Get()) {
    return;
  }

  constexpr i64 kMicrosPerSecond = 1'000'000;
  const i64 total = i64{*tv_sec} * kMicrosPerSecond + i64{*tv_usec};
  const i64 scaled = static_cast<i64>(HostLength(static_cast<f64>(total), GetGuestTimeScalar()));
  i64 scaled_sec = scaled / kMicrosPerSecond;
  i64 scaled_usec = scaled % kMicrosPerSecond;
  if (scaled_usec < 0) {
    scaled_usec += kMicrosPerSecond;
    --scaled_sec;
  }
  *tv_sec = static_cast<i32>(scaled_sec);
  *tv_usec = static_cast<i32>(scaled_usec);
}

}  // namespace rex
