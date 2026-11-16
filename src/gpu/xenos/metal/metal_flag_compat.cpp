// SPDX-License-Identifier: BSD-3-Clause
#include <memory>
#include <string>
#include <vector>

#include "compat.h"

REXCVAR_DECLARE(bool, async_shader_compilation);
REXCVAR_DECLARE(bool, clear_memory_page_state);
REXCVAR_DECLARE(bool, depth_float24_convert_in_pixel_shader);
REXCVAR_DECLARE(bool, depth_float24_round);
REXCVAR_DECLARE(bool, depth_transfer_not_equal_test);
REXCVAR_DECLARE(std::string, dump_shaders);
REXCVAR_DECLARE(bool, gamma_render_target_as_unorm16);
REXCVAR_DECLARE(bool, gpu_allow_invalid_fetch_constants);
REXCVAR_DECLARE(bool, snorm16_render_target_full_range);
REXCVAR_DECLARE(bool, store_shaders);
REXCVAR_DECLARE(bool, gpu_ring_reinit_sync);
REXCVAR_DECLARE(bool, use_fuzzy_alpha_epsilon);
REXCVAR_DECLARE(bool, draw_resolution_scaled_texture_offsets);
REXCVAR_DECLARE(std::string, log_file);
REXCVAR_DECLARE(bool, vsync);

bool metal_cvar_async_shader_compilation = true;
bool metal_cvar_clear_memory_page_state = true;
bool metal_cvar_depth_float24_convert_in_pixel_shader = false;
bool metal_cvar_depth_float24_round = false;
bool metal_cvar_depth_transfer_not_equal_test = true;
std::string metal_cvar_dump_shaders;
bool metal_cvar_gamma_render_target_as_unorm16 = true;
bool metal_cvar_gpu_allow_invalid_fetch_constants = false;
bool metal_cvar_snorm16_render_target_full_range = true;
bool metal_cvar_store_shaders = true;
bool metal_cvar_gpu_ring_reinit_sync = true;
bool metal_cvar_use_fuzzy_alpha_epsilon = false;
bool metal_cvar_draw_resolution_scaled_texture_offsets = true;
std::string metal_cvar_log_file;
bool metal_cvar_vsync = true;
