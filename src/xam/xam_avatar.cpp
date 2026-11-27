/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "xam/xam_ui.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include "xam/xam_bodies.h"

namespace rex {
namespace xam {

u32 XamAvatarInitialize_entry([[maybe_unused]] u32 unk1, [[maybe_unused]] u32 unk2,
                              [[maybe_unused]] u32 processor_number,
                              [[maybe_unused]] MappedU32 function_ptrs,
                              [[maybe_unused]] MappedVoid unk5, [[maybe_unused]] u32 unk6) {
  return ~0u;
}

void XamAvatarShutdown_entry() {}

// ---- Ported from the bo2-360-nx stub backfill: no avatar assets ----
u32 XamAvatarGetAssetsResultSize_entry(u32, MappedU32 result_size, MappedU32 gpu_size) {
  if (!result_size || !gpu_size) {
    return kernel::X_E_INVALIDARG;
  }
  *result_size = 0;
  *gpu_size = 0;
  return kernel::X_ERROR_SUCCESS;
}

u32 XamAvatarGetInstrumentation_entry(u64, MappedU32 output) {
  if (output) {
    *output = 0;
  }
  return 1;
}

}  // namespace xam
}  // namespace rex

REX_XAM_BODY(__imp__XamAvatarInitialize, rex::xam::XamAvatarInitialize_entry)
REX_XAM_BODY(__imp__XamAvatarShutdown, rex::xam::XamAvatarShutdown_entry)
REX_XAM_BODY(__imp__XamAvatarGetAssetsResultSize, rex::xam::XamAvatarGetAssetsResultSize_entry)
REX_XAM_BODY(__imp__XamAvatarGetInstrumentation, rex::xam::XamAvatarGetInstrumentation_entry)
