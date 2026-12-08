// SPDX-License-Identifier: 0BSD
// Deterministic benchmark pieces: the frame-locked guest clock (clock.frame_lock_hz) and spin
// accounting (SpinScope). Its own binary: the lock reads its setting once, at the first clock use.
#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

#include <rex/chrono.h>
#include <rex/platform/thread.h>

#include "base/core_settings.h"

using rex::Clock;
using rex::u64;

namespace {
int g_failed = 0;
void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAILED: %s\n", what);
    ++g_failed;
  }
}
#define CHECK(x) Check((x), #x)
}  // namespace

int main() {
  CHECK(rex::GetClockSettings().frame_lock_hz.SetText(rex::SettingLayer::kTitle, "100").has_value());
  CHECK(rex::GetClockSettings().frame_lock_stall_ms.SetText(rex::SettingLayer::kTitle, "1000").has_value());
  Clock::SetGuestTickFrequency(50000000);
  CHECK(Clock::IsFrameLocked());
  const u64 step = 50000000 / 100;
  Clock::OnGuestFrame();
  const u64 t0 = Clock::QueryGuestTickCount();
  // 30 ms of wall time inside one frame: guest time stops at the frame's step (10 ms).
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK(Clock::QueryGuestTickCount() - t0 <= step);
  // Each slow frame still covers exactly one step.
  u64 prev = Clock::QueryGuestTickCount();
  for (int i = 0; i < 5; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    Clock::OnGuestFrame();
    const u64 now = Clock::QueryGuestTickCount();
    CHECK(now >= prev);  // never goes back
    prev = now;
  }
  CHECK(prev - t0 + step / 10 >= 5 * step);  // t0 is read a few ticks after its frame began
  CHECK(prev - t0 <= 6 * step + step / 10);  // the last frame's step, plus the time since it began
  CHECK(Clock::GetFrameLockStalls() == 0);
  // A stall (no frame for longer than frame_lock_stall_ms) lets guest time run with wall time again.
  const u64 before = Clock::QueryGuestTickCount();
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  CHECK(Clock::QueryGuestTickCount() - before > step + 50000000 / 10);
  Clock::OnGuestFrame();
  CHECK(Clock::GetFrameLockStalls() == 1);

  // Spin scopes count only the outermost scope, and only when enabled.
  { rex::platform::SpinScope off; }  // before EnableSpinCount: free, nothing recorded
  rex::platform::EnableSpinCount();
  CHECK(rex::platform::SpinCountEnabled());
  {
    rex::platform::SpinScope outer;
    for (int i = 0; i < 100; ++i) rex::platform::MaybeYield();  // nested scopes inside MaybeYield
  }
  std::pair<u64, int> acc{0, 0};
  rex::platform::ForEachSpinCount(
      [](u64, u64 instr, void* ctx) {
        auto* p = static_cast<std::pair<u64, int>*>(ctx);
        p->first += instr;
        ++p->second;
      },
      &acc);
#if defined(__APPLE__)
  CHECK(acc.second == 1);
  CHECK(acc.first > 100 * 500);  // a sched_yield is ~1700 instructions
#endif
  std::printf(g_failed ? "bench_clock_tests: %d FAILED\n" : "bench_clock_tests: ok\n", g_failed);
  return g_failed ? 1 : 0;
}
