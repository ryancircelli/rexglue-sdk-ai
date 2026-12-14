/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 * @modified    2026 - Register layouts are the shared rex::xenos::reg ones.
 */

#pragma once

#include <cstdint>
#include <cstdlib>

#include <rex/assert.h>
#include <rex/graphics/xenos.h>
#include <rex/xenos/register.h>

namespace rex::gpu::v10 {

// Register indices by the port's names, from its own table (which also names a few registers the
// shared table leaves out).
enum Register {
#define XE_GPU_REGISTER(index, type, name) XE_GPU_REG_##name = index,
#include <rex/graphics/register_table.inc>
#undef XE_GPU_REGISTER
};

namespace reg {
// Every register layout is the shared one, so register values pass between the Metal driver and
// the shared GPU code without conversion. Register indices are reg::X::kRegisterIndex.
using namespace ::rex::xenos::reg;
}  // namespace reg

}  // namespace rex::gpu::v10
