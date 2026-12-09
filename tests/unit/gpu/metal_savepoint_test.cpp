// SPDX-License-Identifier: BSD-3-Clause

#include "rex_test.h"

#include "gpu/xenos/metal/port/rex/graphics/metal/metal_savepoint.h"

namespace {

struct SavepointProcessor {
  bool can_drain = true;
  bool drained = false;
  int guest_value = 0;

  bool DrainForCheckpoint() {
    drained = can_drain;
    return drained;
  }

  void SyncGpuOutputToGuest(bool discard) {
    REQUIRE(drained);
    REQUIRE_FALSE(discard);
    guest_value = 42;
  }
};

}  // namespace

REX_TEST_CASE("Metal save-point capture flushes watched resolves into guest RAM",
              "[gpu][savepoint]") {
  SavepointProcessor cp;
  SECTION("after a successful drain") {
    REQUIRE(rex::gpu::v10::metal::PrepareSavepointCapture(cp));
    CHECK(cp.guest_value == 42);
  }
  SECTION("a failed drain aborts capture") {
    cp.can_drain = false;
    CHECK_FALSE(rex::gpu::v10::metal::PrepareSavepointCapture(cp));
    CHECK(cp.guest_value == 0);
  }
}
