// SPDX-License-Identifier: BSD-3-Clause
#include "rex_test.h"

#include <rex/ui/fps_telemetry_c.h>

TEST_CASE("fps telemetry round trips and resets", "[base]") {
  rex_runtime_reset_fps();
  RexFpsTelemetry out = {};
  rex_runtime_get_fps(&out);
  CHECK(out.frame_count == 0);
  CHECK(out.display_fps == 0.0f);

  RexFpsTelemetry in = {};
  in.game_fps = 30.0f;
  in.display_fps = 60.0f;
  in.frame_time_ms = 33.3f;
  in.frame_gen_active = 1;
  in.upscale_active = 1;
  in.frame_count = 1234;
  rex_runtime_report_fps(&in);
  rex_runtime_get_fps(&out);
  CHECK(out.game_fps == 30.0f);
  CHECK(out.display_fps == 60.0f);
  CHECK(out.frame_gen_active == 1);
  CHECK(out.upscale_active == 1);
  CHECK(out.frame_count == 1234);

  rex_runtime_report_fps(nullptr);  // ignored
  rex_runtime_get_fps(nullptr);
  rex_runtime_reset_fps();
  rex_runtime_get_fps(&out);
  CHECK(out.frame_count == 0);
  CHECK(out.frame_gen_active == 0);
}
