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
#include "kernel/categories.h"
#include <rex/ppc/hook.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/types/status.h>
#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace rex::kernel::xboxkrnl {

/**
 * Exits the title on a return to firmware.
 *
 * @param routine The reentry routine, which must be 1 (HalRebootRoutine).
 */
void HalReturnToFirmware_entry(u32 routine) {
  REX_ASSERT(routine == 1);
  REXKRNL_INFO("Title requested a return to firmware");
  kernel::GetCurrentState().ExitTitle(rex::kernel::TitleExitReason::kHardExit);
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__HalReturnToFirmware, rex::kernel::xboxkrnl::HalReturnToFirmware_entry)

REX_EXPORT_STUB_RETURN(__imp__HalGetCurrentAVPack, 0);
REX_EXPORT_STUB_RETURN(__imp__HalGpioControl, 0xC0000001);
REX_EXPORT_STUB_RETURN(__imp__HalOpenCloseODDTray, 0);
REX_EXPORT_STUB_RETURN(__imp__HalReadWritePCISpace, 0xC0000001);
REX_EXPORT_STUB_RETURN(__imp__HalRegisterPowerDownNotification, 0);
REX_EXPORT_STUB_RETURN(__imp__HalRegisterSMCNotification, 0);
REX_EXPORT_STUB_RETURN(__imp__HalSendSMCMessage, 0);
REX_EXPORT_STUB_RETURN(__imp__HalSetAudioEnable, 0);
REX_EXPORT_STUB_RETURN(__imp__HalIsExecutingPowerDownDpc, 0);
REX_EXPORT_STUB_RETURN(__imp__HalGetPowerUpCause, 0);
REX_EXPORT_STUB_RETURN(__imp__HalRegisterPowerDownCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__HalRegisterBackgroundModeTransitionCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__HalClampUnclampOutputDACs, 0);
REX_EXPORT_STUB_RETURN(__imp__HalPowerDownToBackgroundMode, 0);
REX_EXPORT_STUB_RETURN(__imp__HalNotifyAddRemoveBackgroundTask, 0);
REX_EXPORT_STUB_RETURN(__imp__HalCallBackgroundModeNotificationRoutines, 0);
REX_EXPORT_STUB_RETURN(__imp__HalGetMemoryInformation, 0);
REX_EXPORT_STUB_RETURN(__imp__HalNotifyBackgroundModeTransitionComplete, 0);
REX_EXPORT_STUB_RETURN(__imp__HalFinalizePowerLossRecovery, 0);
REX_EXPORT_STUB_RETURN(__imp__HalSetPowerLossRecovery, 0);
REX_EXPORT_STUB_RETURN(__imp__HalRegisterXamPowerDownCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__HalRegisterHdDvdRomNotification, 0);
REX_EXPORT_STUB_RETURN(__imp__HalGetNotedArgonErrors, 0);
REX_EXPORT_STUB_RETURN(__imp__HalReadArgonEeprom, 0xC0000001);
REX_EXPORT_STUB_RETURN(__imp__HalWriteArgonEeprom, 0xC0000001);
REX_EXPORT_STUB_RETURN(__imp__HalConfigureVeDevice, 0);
