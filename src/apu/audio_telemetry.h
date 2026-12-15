// SPDX-License-Identifier: 0BSD
#pragma once

#include <array>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include "rex/platform.h"
#if defined(__APPLE__)
#include <time.h>
#endif

namespace rex::apu::telemetry {

struct Snapshot {
  uint64_t callbacks = 0;
  uint64_t frames_pulled = 0;
  uint64_t starved_periods = 0;
  uint64_t wake_p50_us = 0;
  uint64_t wake_p99_us = 0;
  std::array<uint64_t, 64> wake_uptime_us{};
  std::array<uint64_t, 64> starved_uptime_us{};
  size_t wake_count = 0;
  size_t starved_count = 0;
};

inline uint64_t NowNs() {
#if defined(__APPLE__)
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
#endif
}

class Counters {
 public:
  void PumpRequested() {
    uint64_t expected = 0;
    requested_ns_.compare_exchange_strong(expected, NowNs(), std::memory_order_relaxed);
  }
  void Callback() { callbacks_.fetch_add(1, std::memory_order_relaxed); }
  void FramesPulled(uint64_t frames) { frames_pulled_.fetch_add(frames, std::memory_order_relaxed); }
  void Starved() {
    starved_.fetch_add(1, std::memory_order_relaxed);
    const uint64_t seq = starve_seq_.fetch_add(1, std::memory_order_relaxed);
    starve_times_[seq % kEventCapacity].store(NowNs() / 1000, std::memory_order_relaxed);
  }
  void PumpWoke() {
    const uint64_t requested = requested_ns_.exchange(0, std::memory_order_relaxed);
    if (!requested) return;
    const uint64_t us = (NowNs() - requested) / 1000;
    constexpr std::array<uint64_t, 12> kBounds = {50, 100, 200, 400, 800, 1600,
                                                   3200, 6400, 12800, 25600, 51200, UINT64_MAX};
    size_t bucket = 0;
    while (bucket + 1 < kBounds.size() && us > kBounds[bucket]) ++bucket;
    wake_hist_[bucket].fetch_add(1, std::memory_order_relaxed);
    wake_total_.fetch_add(1, std::memory_order_relaxed);
    // Keep event timestamps for actual late wakes; normal audio-period wakes
    // would otherwise evict them from the short ring before the next report.
    if (us > 2000) {
      const uint64_t seq = wake_seq_.fetch_add(1, std::memory_order_relaxed);
      wake_times_[seq % kEventCapacity].store(NowNs() / 1000, std::memory_order_relaxed);
    }
  }
  Snapshot Take() {
    Snapshot out;
    out.callbacks = callbacks_.exchange(0, std::memory_order_relaxed);
    out.frames_pulled = frames_pulled_.exchange(0, std::memory_order_relaxed);
    out.starved_periods = starved_.exchange(0, std::memory_order_relaxed);
    const uint64_t total = wake_total_.exchange(0, std::memory_order_relaxed);
    std::array<uint64_t, 12> counts{};
    for (size_t i = 0; i < counts.size(); ++i) counts[i] = wake_hist_[i].exchange(0, std::memory_order_relaxed);
    out.wake_p50_us = Percentile(counts, total, 50);
    out.wake_p99_us = Percentile(counts, total, 99);
    CopyRecent(wake_times_, wake_seq_, wake_reported_, out.wake_uptime_us, out.wake_count);
    CopyRecent(starve_times_, starve_seq_, starve_reported_, out.starved_uptime_us,
               out.starved_count);
    return out;
  }

 private:
  static constexpr size_t kEventCapacity = 64;
  static void CopyRecent(std::array<std::atomic<uint64_t>, kEventCapacity>& from,
                         std::atomic<uint64_t>& seq, uint64_t& reported,
                         std::array<uint64_t, kEventCapacity>& to, size_t& count) {
    const uint64_t end = seq.load(std::memory_order_relaxed);
    count = static_cast<size_t>(std::min<uint64_t>(end, kEventCapacity));
    const uint64_t begin = std::max<uint64_t>(reported, end - count);
    count = static_cast<size_t>(end - begin);
    for (size_t i = 0; i < count; ++i) to[i] = from[(begin + i) % kEventCapacity].load(std::memory_order_relaxed);
    reported = end;
  }
  static uint64_t Percentile(const std::array<uint64_t, 12>& counts, uint64_t total, uint64_t pct) {
    if (!total) return 0;
    const uint64_t target = (total * pct + 99) / 100;
    uint64_t sum = 0;
    constexpr std::array<uint64_t, 12> kBounds = {50, 100, 200, 400, 800, 1600,
                                                   3200, 6400, 12800, 25600, 51200, 51200};
    for (size_t i = 0; i < counts.size(); ++i) {
      sum += counts[i];
      if (sum >= target) return kBounds[i];
    }
    return kBounds.back();
  }
  std::atomic<uint64_t> callbacks_{0}, frames_pulled_{0}, starved_{0};
  std::atomic<uint64_t> requested_ns_{0}, wake_total_{0};
  std::array<std::atomic<uint64_t>, 12> wake_hist_{};
  std::atomic<uint64_t> wake_seq_{0}, starve_seq_{0};
  std::array<std::atomic<uint64_t>, kEventCapacity> wake_times_{}, starve_times_{};
  uint64_t wake_reported_ = 0, starve_reported_ = 0;
};

inline bool IsVerboseLogEnv(std::optional<std::string_view> value) {
  if (!value || value->empty()) {
    return false;
  }
  std::string lowered(*value);
  std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return lowered == "1" || lowered == "true" || lowered == "yes" || lowered == "on";
}

inline std::string FormatTimestampList(const std::array<uint64_t, 64>& values, size_t count) {
  const size_t n = std::min(count, values.size());
  std::string out;
  for (size_t i = 0; i < n; ++i) {
    if (i) {
      out += ',';
    }
    out += std::to_string(values[i]);
  }
  return out;
}

inline std::string FormatVerboseTelemetryLine(const Snapshot& stats) {
  std::string out = "[audio] callbacks=";
  out += std::to_string(stats.callbacks);
  out += " frames_pulled=";
  out += std::to_string(stats.frames_pulled);
  out += " starved_periods=";
  out += std::to_string(stats.starved_periods);
  out += " pump_wake_late_p50_us=";
  out += std::to_string(stats.wake_p50_us);
  out += " pump_wake_late_p99_us=";
  out += std::to_string(stats.wake_p99_us);
  out += " wake_uptime_us=";
  out += FormatTimestampList(stats.wake_uptime_us, stats.wake_count);
  out += " starved_uptime_us=";
  out += FormatTimestampList(stats.starved_uptime_us, stats.starved_count);
  return out;
}

REX_API Counters& GetCounters();

}  // namespace rex::apu::telemetry
