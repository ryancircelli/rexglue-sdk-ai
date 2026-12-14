// SPDX-License-Identifier: 0BSD
#include <rex/bench.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <format>
#include <map>
#include <string>
#include <vector>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/platform/thread.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include <rex/platform.h>
#include "base/core_settings.h"
#if defined(__APPLE__) && !REX_PLATFORM_IOS
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/resource.h>
#include <unistd.h>
// Private libproc flavors (xnu bsd/sys/proc_info_private.h), checked on macOS 27: thread ids, and per-thread counts
// {u64 levels; per perf level (0 = P cores) instr, cycles, user, system (mach ticks), energy}.
#ifndef PROC_PIDLISTTHREADIDS
#define PROC_PIDLISTTHREADIDS 28
#endif
#ifndef PROC_PIDTHREADCOUNTS
#define PROC_PIDTHREADCOUNTS 34
#endif
#endif

namespace rex {

BenchSettings& GetBenchSettings() {
  static BenchSettings& settings = [] -> BenchSettings& {
    static BenchSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "bench settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

}  // namespace rex

namespace rex::bench {
namespace {


struct ThreadCounts {
  std::string name;
  u64 instr[2] = {}, cycles[2] = {}, cpu_ns[2] = {};  // [0] performance cores, [1] efficiency cores
  u64 spin = 0;                                          // instructions in rex::platform::SpinScope
};
struct Snapshot {
  double wall_s = 0;
  u64 instr = 0, cycles = 0, pinstr = 0, cpu_ns = 0, pcpu_ns = 0;
  std::map<u64, ThreadCounts> threads;
};

std::atomic<u64> g_frame{0};
std::atomic<i64> g_arm_frame{-1};  // frame the window starts at
std::atomic<u64> g_gpu_ns{0};
std::atomic<int> g_state{0};  // 0 waiting, 1 in the window, 2 done
Snapshot g_start;
u64 g_start_stalls = 0, g_start_gpu = 0;
std::string g_reason;

[[maybe_unused]] double MachToNs() {  // only Mac code calls it
#if defined(__APPLE__) && !REX_PLATFORM_IOS
  static const double r = [] {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return double(tb.numer) / tb.denom;
  }();
  return r;
#else
  return 1.0;
#endif
}

Snapshot Take() {
  Snapshot s;
  s.wall_s = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
#if defined(__APPLE__) && !REX_PLATFORM_IOS
  const int pid = getpid();
  rusage_info_v6 r{};
  if (proc_pid_rusage(pid, RUSAGE_INFO_V6, reinterpret_cast<rusage_info_t*>(&r)) == 0) {
    s.instr = r.ri_instructions;
    s.cycles = r.ri_cycles;
    s.pinstr = r.ri_pinstructions;
    s.cpu_ns = u64((r.ri_user_time + r.ri_system_time) * MachToNs());
    s.pcpu_ns = u64((r.ri_user_ptime + r.ri_system_ptime) * MachToNs());
  }
  std::vector<u64> ids(1024);
  const int n = proc_pidinfo(pid, PROC_PIDLISTTHREADIDS, 0, ids.data(), int(ids.size() * sizeof(u64)));
  for (int i = 0; i < n / int(sizeof(u64)); ++i) {
    u64 buf[32] = {};
    if (proc_pidinfo(pid, PROC_PIDTHREADCOUNTS, ids[i], buf, sizeof(buf)) < 56) continue;
    ThreadCounts t;
    const int levels = std::min<int>(int(buf[0] & 0xffff), 2);
    for (int lv = 0; lv < levels; ++lv) {
      const u64* b = buf + 1 + lv * 5;
      t.instr[lv] = b[0];
      t.cycles[lv] = b[1];
      t.cpu_ns[lv] = u64((b[2] + b[3]) * MachToNs());
    }
    proc_threadinfo ti{};
    if (proc_pidinfo(pid, PROC_PIDTHREADID64INFO, ids[i], &ti, sizeof(ti)) > 0) t.name = ti.pth_name;
    s.threads[ids[i]] = std::move(t);
  }
  rex::platform::ForEachSpinCount(
      [](u64 tid, u64 instr, void* ctx) {
        auto& m = static_cast<Snapshot*>(ctx)->threads;
        if (auto it = m.find(tid); it != m.end()) it->second.spin = instr;
      },
      &s);
#endif
  return s;
}

std::string JsonEscape(const std::string& in) {
  std::string out;
  for (char c : in) {
    if (c == '"' || c == '\\') out += '\\';
    if (u8(c) >= 0x20) out += c;
  }
  return out;
}

void Finish(u64 frames) {
  const Snapshot end = Take();
  const double gpu_ms = double(g_gpu_ns.load() - g_start_gpu) / 1e6;
  const u64 stalls = Clock::GetFrameLockStalls() - g_start_stalls;
  std::string th;
  u64 spin_total = 0;
  for (const auto& [tid, e] : end.threads) {
    auto it = g_start.threads.find(tid);
    ThreadCounts b = it != g_start.threads.end() ? it->second : ThreadCounts{};  // a thread born in the window: 0
    const u64 instr = e.instr[0] + e.instr[1] - b.instr[0] - b.instr[1];
    const u64 cyc = e.cycles[0] + e.cycles[1] - b.cycles[0] - b.cycles[1];
    const u64 ns = e.cpu_ns[0] + e.cpu_ns[1] - b.cpu_ns[0] - b.cpu_ns[1];
    const u64 pns = e.cpu_ns[0] - b.cpu_ns[0];
    const u64 spin = e.spin - b.spin;
    spin_total += spin;
    if (!instr && !ns) continue;
    th += std::format("{}{{\"tid\":{},\"name\":\"{}\",\"instr\":{},\"spin_instr\":{},\"cycles\":{},\"cpu_ms\":{:.3f},"
                      "\"p_cpu_ms\":{:.3f}}}",
                      th.empty() ? "" : ",\n  ", tid, JsonEscape(e.name), instr, spin, cyc, ns / 1e6, pns / 1e6);
  }
  const double wall = end.wall_s - g_start.wall_s;
  const std::string json = std::format(
      "{{\"frames\":{},\"wall_s\":{:.3f},\"fps\":{:.2f},\"frame_lock_hz\":{},\"stall_frames\":{},\"reason\":\"{}\",\n"
      "\"instr\":{},\"spin_instr\":{},\"cycles\":{},\"p_instr\":{},\"cpu_ms\":{:.3f},\"p_cpu_ms\":{:.3f},\"gpu_ms\":{:.3f},\n"
      "\"threads\":[\n  {}]}}\n",
      frames, wall, frames / wall, GetClockSettings().frame_lock_hz.Get(), stalls, JsonEscape(g_reason),
      end.instr - g_start.instr, spin_total, end.cycles - g_start.cycles, end.pinstr - g_start.pinstr,
      (end.cpu_ns - g_start.cpu_ns) / 1e6, (end.pcpu_ns - g_start.pcpu_ns) / 1e6, gpu_ms, th);
  const std::string path = GetBenchSettings().out.Get();
  if (!path.empty()) {
    if (FILE* f = std::fopen(path.c_str(), "w")) {
      std::fwrite(json.data(), 1, json.size(), f);
      std::fclose(f);
    } else {
      REXLOG_WARN("[bench] cannot write {}", path);
    }
  }
  std::string line = json;
  for (char& c : line) if (c == '\n') c = ' ';
  REXLOG_INFO("[bench] json {}", line);  // the whole result in the log too, for runners that cannot pass a path
  REXLOG_INFO("[bench] done: {} frames in {:.1f} s ({:.1f} fps), {:.1f} M instructions/frame ({:.1f} M of them spin), {:.2f} GPU ms/frame, "
              "{} stall frames -> {}",
              frames, wall, frames / wall, double(end.instr - g_start.instr) / frames / 1e6, double(spin_total) / frames / 1e6, gpu_ms / frames, stalls,
              path.empty() ? "log" : path);
}

}  // namespace

bool Enabled() {
  static const bool on = [] {
    const bool b = GetBenchSettings().frames.Get() > 0;
    if (b) rex::platform::EnableSpinCount();
    return b;
  }();
  return on;
}

void Arm(const char* reason) {
  if (!Enabled()) return;
  i64 expected = -1;
  const i64 at = i64(g_frame.load()) + std::max(0, GetBenchSettings().warmup_frames.Get());
  if (g_arm_frame.compare_exchange_strong(expected, at)) {
    g_reason = reason ? reason : "";
    // A fast-forwarded boot (guest_time_scale, e.g. 2) ends here: the window and what leads to it run at 1x.
    if (Clock::GetGuestTimeScalar() != 1.0) {
      REXLOG_INFO("[bench] guest_time_scale {} -> 1 for the window", Clock::GetGuestTimeScalar());
      Clock::SetGuestTimeScalar(1.0);
    }
    REXLOG_INFO("[bench] armed ({}): window of {} frames starts at frame {}", g_reason, GetBenchSettings().frames.Get(), at);
  }
}

void AddGpuNs(u64 ns) {
  g_gpu_ns.fetch_add(ns, std::memory_order_relaxed);
}

void OnFrame() {
  Clock::OnGuestFrame();
  if (!Enabled()) return;
  const u64 frame = g_frame.fetch_add(1) + 1;
  if (static const int at = GetBenchSettings().arm_frame.Get(); at >= 0 && frame == u64(at)) {
    Arm("bench_arm_frame");
  }
  const i64 start = g_arm_frame.load();
  const int state = g_state.load();
  if (state == 0 && start >= 0 && i64(frame) >= start) {
    g_start = Take();
    g_start_stalls = Clock::GetFrameLockStalls();
    g_start_gpu = g_gpu_ns.load();
    g_state = 1;
    REXLOG_INFO("[bench] window start at frame {}", frame);
  } else if (state == 1 && i64(frame) >= start + GetBenchSettings().frames.Get()) {
    g_state = 2;
    Finish(frame - u64(start));
  }
}

}  // namespace rex::bench
