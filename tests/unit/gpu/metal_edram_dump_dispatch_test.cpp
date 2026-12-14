// SPDX-License-Identifier: BSD-3-Clause

#include "rex_test.h"

#include <cstdint>

#include "gpu/xenos/metal/port/rex/graphics/metal/metal_edram_dump_dispatch.h"

using rex::gpu::v10::metal::ComputeEdramDumpDispatchGeometry;
using rex::gpu::v10::metal::EdramDumpDispatchGeometry;
using rex::gpu::v10::metal::kEdramDumpDefaultThreadsX;
using rex::gpu::v10::metal::kEdramDumpDefaultThreadsY;

TEST_CASE("metal_edram_dump_dispatch preserves default 40x16 when within hardware limit",
          "[gpu][metal]") {
  for (uint32_t max_tpg : {0u, 640u, 1024u}) {
    const EdramDumpDispatchGeometry g = ComputeEdramDumpDispatchGeometry(6u, 12u, max_tpg);
    CHECK(g.threads_per_group_x == kEdramDumpDefaultThreadsX);
    CHECK(g.threads_per_group_y == kEdramDumpDefaultThreadsY);
    CHECK(g.groups_x == 6u);
    CHECK(g.groups_y == 12u);
  }
}

TEST_CASE("metal_edram_dump_dispatch clamps threadgroup below 640 without changing grid coverage",
          "[gpu][metal]") {
  const EdramDumpDispatchGeometry g512 = ComputeEdramDumpDispatchGeometry(6u, 12u, 512u);
  CHECK(g512.threads_per_group_x == 40u);
  CHECK(g512.threads_per_group_y == 8u);
  CHECK(g512.threads_per_group_x * g512.threads_per_group_y <= 512u);
  CHECK(g512.groups_x * g512.threads_per_group_x == 6u * 40u);
  CHECK(g512.groups_y * g512.threads_per_group_y == 12u * 16u);

  const EdramDumpDispatchGeometry g256 = ComputeEdramDumpDispatchGeometry(3u, 5u, 256u);
  CHECK(g256.threads_per_group_x == 40u);
  CHECK(g256.threads_per_group_y == 4u);
  CHECK(g256.threads_per_group_x * g256.threads_per_group_y <= 256u);
  CHECK(g256.groups_x * g256.threads_per_group_x == 3u * 40u);
  CHECK(g256.groups_y * g256.threads_per_group_y == 5u * 16u);

  // Exhaustive sweep across every possible pipeline threadgroup cap [1, 1024].
  constexpr uint32_t kDefaultGroupsX = 11u;
  constexpr uint32_t kDefaultGroupsY = 45u;
  for (uint32_t max_tpg = 1u; max_tpg <= 1024u; ++max_tpg) {
    const EdramDumpDispatchGeometry g =
        ComputeEdramDumpDispatchGeometry(kDefaultGroupsX, kDefaultGroupsY, max_tpg);
    REQUIRE(g.threads_per_group_x > 0u);
    REQUIRE(g.threads_per_group_y > 0u);
    REQUIRE(g.threads_per_group_x * g.threads_per_group_y <= max_tpg);
    REQUIRE(g.groups_x * g.threads_per_group_x == kDefaultGroupsX * kEdramDumpDefaultThreadsX);
    REQUIRE(g.groups_y * g.threads_per_group_y == kDefaultGroupsY * kEdramDumpDefaultThreadsY);
  }
}
