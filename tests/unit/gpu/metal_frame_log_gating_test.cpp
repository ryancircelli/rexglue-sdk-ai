// SPDX-License-Identifier: BSD-3-Clause

#include "rex_test.h"

#include "gpu/xenos/metal/port/rex/graphics/metal/metal_frame_log.h"

REX_TEST_CASE("Metal frame CSV log defaults off on iOS and respects overrides",
              "[gpu][metal_frame_log]") {
  using rex::gpu::v10::metal::frame_log::ShouldEnable;

  SECTION("platform defaults with no explicit overrides") {
    CHECK_FALSE(ShouldEnable(/*is_ios=*/true, /*cvar_value=*/false,
                             /*cvar_explicit=*/false, /*env_value=*/nullptr));
    CHECK(ShouldEnable(/*is_ios=*/false, /*cvar_value=*/true,
                       /*cvar_explicit=*/false, /*env_value=*/nullptr));
  }

  SECTION("explicit cvar overrides platform default") {
    CHECK(ShouldEnable(/*is_ios=*/true, /*cvar_value=*/true,
                       /*cvar_explicit=*/true, /*env_value=*/nullptr));
    CHECK_FALSE(ShouldEnable(/*is_ios=*/false, /*cvar_value=*/false,
                             /*cvar_explicit=*/true, /*env_value=*/nullptr));
  }

  SECTION("REX_METAL_FRAME_LOG enables logging on iOS") {
    for (const char* truthy : {"1", "true", "TRUE", "True", "yes", "on", "ON"}) {
      CHECK(ShouldEnable(/*is_ios=*/true, /*cvar_value=*/false,
                         /*cvar_explicit=*/false, truthy));
    }
  }

  SECTION("REX_METAL_FRAME_LOG disables logging on macOS and overrides cvar") {
    for (const char* falsy : {"0", "false", "FALSE", "no", "off", "OFF"}) {
      CHECK_FALSE(ShouldEnable(/*is_ios=*/false, /*cvar_value=*/true,
                               /*cvar_explicit=*/true, falsy));
      CHECK_FALSE(ShouldEnable(/*is_ios=*/true, /*cvar_value=*/true,
                               /*cvar_explicit=*/true, falsy));
    }
  }

  SECTION("empty or unrecognized env falls back to cvar or platform default") {
    CHECK_FALSE(ShouldEnable(/*is_ios=*/true, /*cvar_value=*/false,
                             /*cvar_explicit=*/false, ""));
    CHECK_FALSE(ShouldEnable(/*is_ios=*/true, /*cvar_value=*/false,
                             /*cvar_explicit=*/false, "invalid"));
    CHECK(ShouldEnable(/*is_ios=*/false, /*cvar_value=*/true,
                       /*cvar_explicit=*/false, "invalid"));
    CHECK(ShouldEnable(/*is_ios=*/true, /*cvar_value=*/true,
                       /*cvar_explicit=*/true, "invalid"));
  }
}
