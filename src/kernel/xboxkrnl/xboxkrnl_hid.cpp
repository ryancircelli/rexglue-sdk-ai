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
 * Reports the keyboard as not connected. Titles check for 0xC000009D (translated to 0x48F
 * ERROR_DEVICE_NOT_CONNECTED) and 0x103 (translated to 0x10D2 ERROR_EMPTY).
 *
 * @param unk1 Always 0.
 * @param unk2 Pointer to unk3 + 2.
 * @param unk3 Pointer to a 20 byte buffer.
 * @return 0xC000009D.
 */
u32 HidReadKeys_entry([[maybe_unused]] u32 unk1, [[maybe_unused]] u32 unk2,
                      [[maybe_unused]] u32 unk3) {
  return 0xC000009D;
}

u32 HidGetCapabilities_entry([[maybe_unused]] u32 unk1, [[maybe_unused]] u32 caps_ptr) {
  return X_STATUS_UNSUCCESSFUL;
}

/**
 * Writes 0 as the time of the last HID input.
 *
 * @param time_ptr Receives the time.
 * @return X_STATUS_SUCCESS.
 */
u32 HidGetLastInputTime_entry(MappedU32 time_ptr) {
  if (time_ptr) {
    *time_ptr = 0;
  }
  return X_STATUS_SUCCESS;
}

u32 HidReadMouseChanges_entry([[maybe_unused]] u32 unk1, [[maybe_unused]] u32 unk2) {
  return X_STATUS_UNSUCCESSFUL;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__HidReadKeys, rex::kernel::xboxkrnl::HidReadKeys_entry)
REX_EXPORT(__imp__HidGetCapabilities, rex::kernel::xboxkrnl::HidGetCapabilities_entry)
REX_EXPORT(__imp__HidGetLastInputTime, rex::kernel::xboxkrnl::HidGetLastInputTime_entry)
REX_EXPORT(__imp__HidReadMouseChanges, rex::kernel::xboxkrnl::HidReadMouseChanges_entry)

REX_EXPORT_STUB_RETURN(__imp__XInputdGetCapabilities, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdReadState, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdWriteState, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdNotify, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdRawState, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdGetDeviceStats, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdResetDevice, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetRingOfLight, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetRFPowerMode, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetRadioFrequency, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdPassThroughRFCommand, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdPowerDownDevice, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdReadTextKeystroke, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdSendStayAliveRequest, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFGetDeviceInfo, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFSetEffect, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFUpdateEffect, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFEffectOperation, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFDeviceControl, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFSetDeviceGain, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFCancelIo, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdFFSetRumble, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdGetLastTextInputTime, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetTextMessengerIndicator, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetTextDeviceKeyLocks, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdGetTextDeviceKeyLocks, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdControl, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetWifiChannel, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdGetDevicePid, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdGetFailedConnectionOrBind, 0xC000009D);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetFailedConnectionOrBindCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__XInputdSetMinMaxAuthDelay, 0);

REX_EXPORT_STUB_RETURN(__imp__DrvSetSysReqCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvSetUserBindingCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvSetContentStorageCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvSetAutobind, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvGetContentStorageNotification, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvXenonButtonPressed, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvBindToUser, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvSetDeviceConfigChangeCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvDeviceConfigChange, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvSetMicArrayStartCallback, 0);
REX_EXPORT_STUB_RETURN(__imp__DrvSetAudioLatencyCallback, 0);
