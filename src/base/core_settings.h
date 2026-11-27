/**
 * @file        base/core_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/path_settings.h>
#include <rex/console_command.h>
#include <rex/result.h>
#include <rex/setting.h>

namespace rex {

class ClockSettings final : public SettingOwner {
 public:
  ClockSettings() : SettingOwner("clock") {}

  REX_SETTING(bool, no_scaling, false,
              "Follows host time and ignores the guest time scalar when true");
  REX_SETTING(f64, guest_time_scale, 1.0,
              "Test fast-forward: run guest time this many times faster than real time (1.0 = off, "
              "applied at start-up, clamped to 0.1..16). Games drive their own physics, audio and "
              "AI from guest time, so values above ~2 can change behaviour; for test routes only.",
              Range{0.1, 16.0});
  REX_SETTING(f64, frame_lock_hz, 0.0,
              "Deterministic benchmark: guest time advances 1/hz per presented frame instead of with "
              "wall time (0 = off). Within a frame it follows wall time but stops at the frame's step, "
              "so a slow or starved frame still covers exactly one step and the game does the same "
              "work per frame. Also fixes the guest date (2026-01-01).",
              kStartupOnly);
  REX_SETTING(i32, frame_lock_stall_ms, 1000,
              "With frame_lock_hz: after this many wall ms without a frame (loading, boot) guest time "
              "runs with wall time again until the next frame, so nothing waits forever on a stopped "
              "clock.",
              kStartupOnly);
  // Call twice some wall seconds apart: tells a slow guest clock from a title that is waiting.
  REX_COMMAND(status, "Log guest and host clock seconds (call twice to compare rates)",
              [](std::string_view) { return LogStatus(); });

 private:
  static Result<void> LogStatus();
};

class PerfSettings final : public SettingOwner {
 public:
  PerfSettings() : SettingOwner("perf") {}

  REX_SETTING(bool, profiler, false, "Start the Tracy profiler at startup when the build has it",
              kStartupOnly);
  REX_SETTING(i32, alloc_stack_depth, 0,
              "Call stack frames Tracy records for each memory allocation, 0 for none",
              Range{0, 32});
};

class BenchSettings final : public SettingOwner {
 public:
  BenchSettings() : SettingOwner("bench") {}
  REX_SETTING(i32, frames, 0,
              "Deterministic benchmark: measure exactly this many presented frames (0 = off). Use "
              "with clock.frame_lock_hz so every frame covers the same guest time. See bench.out.",
              kStartupOnly);
  REX_SETTING(i32, warmup_frames, 0, "Frames between the window being armed and its start.",
              kStartupOnly);
  REX_SETTING(i32, arm_frame, -1,
              "Arm the window at this presented frame number; -1 = the game arms it (its own scene "
              "start).",
              kStartupOnly);
  REX_SETTING(std::string, out, "", "Write the window's result here as JSON (empty = log only).",
              kStartupOnly);
};
REX_API ClockSettings& GetClockSettings();
REX_API BenchSettings& GetBenchSettings();

REX_API PerfSettings& GetPerfSettings();

namespace detail {

inline void RegisterCoreSettings() {
  (void)GetClockSettings();
  (void)GetBenchSettings();
  (void)GetPerfSettings();
  (void)REX_PATHS();
}

}  // namespace detail

}  // namespace rex
