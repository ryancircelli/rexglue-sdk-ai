// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <cstdint>
namespace rex::gpu {
#define REXGPU_REGISTER(index, type, name) inline constexpr uint32_t XE_GPU_REG_##name = index;
#include <rex/xenos/register_table.inc>
#undef REXGPU_REGISTER
}
