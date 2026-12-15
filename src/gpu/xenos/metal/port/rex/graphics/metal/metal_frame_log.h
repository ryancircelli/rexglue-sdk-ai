#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

namespace rex::gpu::v10::metal::frame_log {
// Decides whether CSV frame logging should be enabled given platform and overrides.
// On iOS, defaults to off unless explicitly enabled via REX_METAL_FRAME_LOG or the cvar.
// On macOS, defaults to on unless explicitly disabled via REX_METAL_FRAME_LOG or the cvar.
inline bool ShouldEnable(bool is_ios, bool cvar_value, bool cvar_explicit,
                         const char* env_value) {
  if (env_value && env_value[0]) {
    std::string lowered(env_value);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lowered == "1" || lowered == "true" || lowered == "on" || lowered == "yes") {
      return true;
    }
    if (lowered == "0" || lowered == "false" || lowered == "off" || lowered == "no") {
      return false;
    }
  }
  if (cvar_explicit) {
    return cvar_value;
  }
  return !is_ios;
}

// Initialized once before launching the guest. Callbacks never perform disk I/O.
void Initialize();
bool Enabled();
uint64_t NowUs();
uint64_t BeginFrame();
uint64_t CurrentFrame();
void SetSynthetic(bool value);
void Warmup(bool active);
void Record(const char* event, uint64_t frame, uint64_t duration_us = 0);
// Metal's presentedTime uses the Core Animation / mach absolute uptime clock.
void Presented(uint64_t frame, double uptime_seconds);
// Trace-only (REX_METAL_GPU_TIME_TRACE): an event stamped at a mach-uptime instant (e.g. MTLCommandBuffer GPUStartTime).
void RecordUptime(const char* event, uint64_t frame, double uptime_seconds, uint64_t duration_us);
// Flush acknowledgement (readiness, docs/readiness.md): the newest guest_swap frame id and the CSV clock
// (time_us) up to which rows are on disk (0 before the first flush). RequestFlush wakes the writer and
// waits up to timeout_ms for a flush that started after the call; true when it happened.
uint64_t FlushedFrame();
uint64_t FlushedUs();
bool RequestFlush(int timeout_ms);
}  // namespace rex::gpu::v10::metal::frame_log
