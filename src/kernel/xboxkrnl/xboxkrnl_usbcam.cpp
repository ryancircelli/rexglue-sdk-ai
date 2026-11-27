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

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>

namespace rex::kernel::xboxkrnl {

/**
 * Reports success without creating a camera, because titles that see a failure skip their
 * initialization and then run on uninitialized data.
 */
u32 XUsbcamCreate_entry([[maybe_unused]] u32 buffer, [[maybe_unused]] u32 buffer_size,
                        [[maybe_unused]] MappedVoid unk3_ptr) {
  return X_STATUS_SUCCESS;
}

/** Reports the camera as not connected. */
u32 XUsbcamGetState_entry() {
  return 0;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__XUsbcamCreate, rex::kernel::xboxkrnl::XUsbcamCreate_entry)
REX_EXPORT(__imp__XUsbcamGetState, rex::kernel::xboxkrnl::XUsbcamGetState_entry)

REX_EXPORT_STUB_RETURN(__imp__XUsbcamSetCaptureMode, 0x32);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamGetConfig, 0x48F);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamSetConfig, 0x32);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamReadFrame, 0x32);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamSnapshot, 0x48F);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamSetView, 0x48F);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamGetView, 0x48F);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamDestroy, 0x32);
REX_EXPORT_STUB_RETURN(__imp__XUsbcamReset, 0x48F);
