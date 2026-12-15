// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        base/fps_telemetry_c.cpp
 * @brief       Process-wide C ABI backing store for live FPS telemetry.
 */

#include <rex/ui/fps_telemetry_c.h>

#include <mutex>

namespace {

// A tiny mutex over a 32-byte struct: the writer runs once a frame and the reader once per HUD
// refresh, so contention is negligible and a torn read is impossible.
std::mutex g_mutex;
RexFpsTelemetry g_snapshot = {};

}  // namespace

extern "C" {

REX_FPS_TELEMETRY_C_API void rex_runtime_report_fps(const RexFpsTelemetry* telemetry) {
  if (!telemetry) {
    return;
  }
  std::lock_guard<std::mutex> guard(g_mutex);
  g_snapshot = *telemetry;
}

REX_FPS_TELEMETRY_C_API void rex_runtime_get_fps(RexFpsTelemetry* out_telemetry) {
  if (!out_telemetry) {
    return;
  }
  std::lock_guard<std::mutex> guard(g_mutex);
  *out_telemetry = g_snapshot;
}

REX_FPS_TELEMETRY_C_API void rex_runtime_reset_fps(void) {
  std::lock_guard<std::mutex> guard(g_mutex);
  g_snapshot = RexFpsTelemetry{};
}

}  // extern "C"
