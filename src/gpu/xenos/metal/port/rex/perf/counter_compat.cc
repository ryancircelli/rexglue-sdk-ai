#include <rex/perf/counter.h>
#include <rex/platform/perf.h>

#include <array>
#include <cstddef>

namespace rex::perf {
namespace {

constexpr std::array<const char*, static_cast<size_t>(CounterId::kCount)> kNames = {
    "frame_time_us", "fps", "draw_calls", "command_buffer_stalls", "vertices_processed",
    "xma_frames_decoded", "audio_frame_latency_us", "buffer_queue_depth",
    "functions_dispatched", "interrupt_dispatches", "active_threads", "apc_queue_depth",
    "critical_region_contentions", "texture_cache_hits", "texture_cache_misses",
    "pipeline_cache_hits", "pipeline_cache_misses"};

const auto& PlatformCounters() {
  static const std::array<::rex::platform::CounterID, kNames.size()> counters = [] {
    std::array<::rex::platform::CounterID, kNames.size()> ids{};
    for (size_t i = 0; i < kNames.size(); ++i) {
      auto id = ::rex::platform::RegisterCounter(kNames[i]);
      ids[i] = id ? *id : ::rex::platform::CounterID::kFrameTimeUs;
    }
    return ids;
  }();
  return counters;
}

size_t Index(CounterId id) { return static_cast<size_t>(id); }

}  // namespace

const char* CounterName(CounterId id) {
  const size_t index = Index(id);
  return index < kNames.size() ? kNames[index] : "unknown";
}

void SetCounter(CounterId id, int64_t value) {
  const size_t index = Index(id);
  if (index < kNames.size()) ::rex::platform::SetCounter(PlatformCounters()[index], value);
}

void IncrementCounter(CounterId id, int64_t delta) {
  const size_t index = Index(id);
  if (index < kNames.size()) ::rex::platform::IncrementCounter(PlatformCounters()[index], delta);
}

int64_t GetCounter(CounterId id) {
  const size_t index = Index(id);
  return index < kNames.size() ? ::rex::platform::GetCounter(PlatformCounters()[index]) : 0;
}

void ResetFrameCounters() { ::rex::platform::ResetFrameCounters(); }

int64_t GetSnapshotCounter(CounterId id) {
  const size_t index = Index(id);
  return index < kNames.size() ? ::rex::platform::GetSnapshotCounter(PlatformCounters()[index]) : 0;
}

void Init() { ::rex::platform::InitCounters(); }

void SetCsvLogPath(const std::string& path) { ::rex::platform::SetCSVLogPath(path); }

void WriteCsvFrame() { ::rex::platform::WriteCSVFrame(); }

void FlushCsv() { ::rex::platform::CloseCSV(); }

}  // namespace rex::perf
