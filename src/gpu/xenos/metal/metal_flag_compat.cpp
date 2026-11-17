// SPDX-License-Identifier: BSD-3-Clause
#include "compat.h"

REXCVAR_DEFINE_BOOL(depth_float24_convert_in_pixel_shader, false, "GPU", "");
REXCVAR_DEFINE_BOOL(depth_float24_round, false, "GPU", "");
REXCVAR_DEFINE_BOOL(depth_transfer_not_equal_test, true, "GPU", "");
REXCVAR_DEFINE_BOOL(gamma_render_target_as_unorm16, true, "GPU", "");
REXCVAR_DEFINE_BOOL(snorm16_render_target_full_range, true, "GPU", "");
REXCVAR_DEFINE_BOOL(store_shaders, true, "GPU", "");
REXCVAR_DEFINE_BOOL(draw_resolution_scaled_texture_offsets, true, "GPU", "");
REXCVAR_DEFINE_STRING(log_file, "", "Logging", "");
