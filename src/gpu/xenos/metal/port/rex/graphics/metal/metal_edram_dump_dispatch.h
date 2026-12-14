// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstdint>

namespace rex::gpu::v10::metal {

inline constexpr uint32_t kEdramDumpDefaultThreadsX = 40u;
inline constexpr uint32_t kEdramDumpDefaultThreadsY = 16u;

struct EdramDumpDispatchGeometry {
  uint32_t groups_x;
  uint32_t groups_y;
  uint32_t threads_per_group_x;
  uint32_t threads_per_group_y;
};

// Computes a threadgroup dispatch for the EDRAM dump compute shader that
// preserves the exact 2D grid (default_groups_x * 40, default_groups_y * 16)
// while keeping threads_per_group_x * threads_per_group_y <=
// max_threads_per_threadgroup. The EDRAM dump kernel indexes exclusively by
// [[thread_position_in_grid]], so any exact divisor factorization of (40, 16)
// writes bit-identical EDRAM contents.
inline EdramDumpDispatchGeometry ComputeEdramDumpDispatchGeometry(
    uint32_t default_groups_x, uint32_t default_groups_y,
    uint32_t max_threads_per_threadgroup) {
  uint32_t tpg_x = kEdramDumpDefaultThreadsX;
  uint32_t tpg_y = kEdramDumpDefaultThreadsY;

  if (max_threads_per_threadgroup > 0u &&
      tpg_x * tpg_y > max_threads_per_threadgroup) {
    while (tpg_y > 1u && tpg_x * tpg_y > max_threads_per_threadgroup) {
      tpg_y >>= 1u;
    }
    if (tpg_x * tpg_y > max_threads_per_threadgroup) {
      static constexpr uint32_t kDivisorsOf40[] = {20u, 10u, 8u, 5u,
                                                   4u,  2u,  1u};
      tpg_x = 1u;
      for (uint32_t candidate : kDivisorsOf40) {
        if (candidate * tpg_y <= max_threads_per_threadgroup) {
          tpg_x = candidate;
          break;
        }
      }
    }
  }

  return EdramDumpDispatchGeometry{
      default_groups_x * (kEdramDumpDefaultThreadsX / tpg_x),
      default_groups_y * (kEdramDumpDefaultThreadsY / tpg_y),
      tpg_x,
      tpg_y,
  };
}

}  // namespace rex::gpu::v10::metal
