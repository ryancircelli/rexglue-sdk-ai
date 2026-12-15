// SPDX-License-Identifier: BSD-3-Clause

#include "rex_test.h"

#include <optional>
#include <string_view>

#include "apu/audio_telemetry.h"

REX_TEST_CASE("Audio verbose telemetry env gating defaults off and parses truthy values",
              "[apu][telemetry]") {
  using rex::apu::telemetry::IsVerboseLogEnv;

  SECTION("unset, empty, and falsy values stay disabled") {
    CHECK_FALSE(IsVerboseLogEnv(std::nullopt));
    for (std::string_view v : {"", "0", "false", "FALSE", "no", "off", "random"}) {
      CHECK_FALSE(IsVerboseLogEnv(v));
    }
  }

  SECTION("truthy values enable verbose telemetry") {
    for (std::string_view v : {"1", "true", "TRUE", "True", "yes", "YES", "on", "ON"}) {
      CHECK(IsVerboseLogEnv(v));
    }
  }
}

REX_TEST_CASE("Audio verbose telemetry line preserves timestamp arrays for diagnostics",
              "[apu][telemetry]") {
  rex::apu::telemetry::Snapshot stats;
  stats.callbacks = 1875;
  stats.frames_pulled = 480000;
  stats.starved_periods = 2;
  stats.wake_p50_us = 100;
  stats.wake_p99_us = 800;

  SECTION("empty timestamp lists") {
    CHECK(rex::apu::telemetry::FormatVerboseTelemetryLine(stats) ==
          "[audio] callbacks=1875 frames_pulled=480000 starved_periods=2 "
          "pump_wake_late_p50_us=100 pump_wake_late_p99_us=800 "
          "wake_uptime_us= starved_uptime_us=");
  }

  SECTION("populated timestamp lists") {
    stats.wake_uptime_us[0] = 110000;
    stats.wake_uptime_us[1] = 220000;
    stats.wake_count = 2;
    stats.starved_uptime_us[0] = 330000;
    stats.starved_count = 1;
    CHECK(rex::apu::telemetry::FormatVerboseTelemetryLine(stats) ==
          "[audio] callbacks=1875 frames_pulled=480000 starved_periods=2 "
          "pump_wake_late_p50_us=100 pump_wake_late_p99_us=800 "
          "wake_uptime_us=110000,220000 starved_uptime_us=330000");
  }
}
