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

#include <atomic>
#include <cstring>

#include <rex/kernel/types/status.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/title_runtime.h>
#include "xam/xam_bodies.h"

namespace rex {
namespace xam {

struct X_NUI_DEVICE_STATUS {
  be_u32 unk0;
  be_u32 unk1;
  be_u32 unk2;
  be_u32 status;
  be_u32 unk4;
  be_u32 unk5;
};
static_assert(sizeof(X_NUI_DEVICE_STATUS) == 24, "Size matters");

u32 XamNuiGetDeviceStatus_entry(GuestPtrT<X_NUI_DEVICE_STATUS> status_ptr) {
  status_ptr.Zero();
  // 0 is not connected.
  status_ptr->status = 0;
  return 0xC0050006;  // No Kinect (Xenia's value); a void export left the struct pointer in r3.
}

u32 XamShowNuiTroubleshooterUI_entry([[maybe_unused]] u32 unk1, [[maybe_unused]] u32 unk2,
                                     [[maybe_unused]] u32 unk3) {
  return 0;
}

// Identifies the Kinect identity session; any non-zero id works with no sensor attached.
u32 XamNuiIdentityGetSessionId_entry() {
  return 0xDEADF00D;
}

// ---- Ported from the bo2-360-nx stub backfill: no Kinect attached (xenia-canary values) ----

u32 XamShowNuiHardwareRequiredUI_entry(u32 flags) {
  if (flags) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }
  return XamShowNuiTroubleshooterUI_entry(0xFF, 0, 0x400000);
}

u32 XamNuiZero_entry() {
  return 0;
}

u64 XamNuiHudGetEngagedTrackingID_entry() {
  return 0;
}

u64 XamNuiSkeletonGetBestSkeletonIndex_entry(i32) {
  return ~u64{0};
}

u32 XamNuiHudSetEngagedTrackingID_entry(u32 id) {
  return id ? kernel::X_E_FAIL : kernel::X_ERROR_SUCCESS;
}

u32 XamNuiCameraSetFlags_entry(u64, u32) {
  return kernel::X_E_DEVICE_NOT_CONNECTED;
}

void XamNuiHudGetVersions_entry(MappedU64 xam_version, MappedU64 xtl_version) {
  if (xam_version) {
    *xam_version = 0;
  }
  if (xtl_version) {
    *xtl_version = 0;
  }
}

/** Canary returns E_FAIL for both a bad record and a missing sensor. */
u32 XamNuiCameraTiltGetStatus_entry(MappedVoid) {
  return kernel::X_E_FAIL;
}

namespace {
std::atomic<u32> g_tilt_callback{0};
}  // namespace

u32 XamNuiCameraTiltSetCallback_entry(u32 callback) {
  g_tilt_callback.store(callback, std::memory_order_relaxed);
  return kernel::X_ERROR_SUCCESS;
}

u32 XamNuiGetDepthCalibration_entry(MappedVoid data) {
  if (!data) {
    return kernel::X_E_INVALIDARG;
  }
  std::memset(data.GetHostPtr(), 0, 0x30);
  return 0xD000000F;  // STATUS_NO_SUCH_FILE with the NT facility bit, as in Canary
}

void XamNuiPlayerEngagementUpdate_entry(u32, u32, MappedVoid data) {
  if (data) {
    std::memset(data.GetHostPtr(), 0, 0x1C);
  }
}

u32 XamNuiFail_entry() {
  return kernel::X_E_FAIL;
}

/** XamIsNuiAutomationEnabled and XamIsNatalPlaybackEnabled. */
u32 XamNuiSuccess_entry(u32, u32) {
  return kernel::X_ERROR_SUCCESS;
}

}  // namespace xam
}  // namespace rex

REX_XAM_BODY(__imp__XamNuiGetDeviceStatus, rex::xam::XamNuiGetDeviceStatus_entry)
REX_XAM_BODY(__imp__XamShowNuiTroubleshooterUI, rex::xam::XamShowNuiTroubleshooterUI_entry)
REX_XAM_BODY(__imp__XamNuiIdentityGetSessionId, rex::xam::XamNuiIdentityGetSessionId_entry)
REX_XAM_BODY(__imp__XamNuiCameraGetTiltControllerType, rex::xam::XamNuiZero_entry)
REX_XAM_BODY(__imp__XamNuiHudGetInitializeFlags, rex::xam::XamNuiZero_entry)
REX_XAM_BODY(__imp__XamNuiHudIsEnabled, rex::xam::XamNuiZero_entry)
REX_XAM_BODY(__imp__XamNuiIsChatMicEnabled, rex::xam::XamNuiZero_entry)
REX_XAM_BODY(__imp__XamNuiIsDeviceReady, rex::xam::XamNuiZero_entry)
REX_XAM_BODY(__imp__XamShowNuiHardwareRequiredUI, rex::xam::XamShowNuiHardwareRequiredUI_entry)
REX_XAM_BODY(__imp__XamNuiHudGetEngagedTrackingID, rex::xam::XamNuiHudGetEngagedTrackingID_entry)
REX_XAM_BODY(__imp__XamNuiSkeletonGetBestSkeletonIndex, rex::xam::XamNuiSkeletonGetBestSkeletonIndex_entry)
REX_XAM_BODY(__imp__XamNuiHudSetEngagedTrackingID, rex::xam::XamNuiHudSetEngagedTrackingID_entry)
REX_XAM_BODY(__imp__XamNuiCameraSetFlags, rex::xam::XamNuiCameraSetFlags_entry)
REX_XAM_BODY(__imp__XamNuiHudGetVersions, rex::xam::XamNuiHudGetVersions_entry)
REX_XAM_BODY(__imp__XamNuiCameraTiltGetStatus, rex::xam::XamNuiCameraTiltGetStatus_entry)
REX_XAM_BODY(__imp__XamNuiCameraTiltSetCallback, rex::xam::XamNuiCameraTiltSetCallback_entry)
REX_XAM_BODY(__imp__XamNuiGetDepthCalibration, rex::xam::XamNuiGetDepthCalibration_entry)
REX_XAM_BODY(__imp__XamNuiPlayerEngagementUpdate, rex::xam::XamNuiPlayerEngagementUpdate_entry)
REX_XAM_BODY(__imp__XamNuiIdentityAbort, rex::xam::XamNuiFail_entry)
REX_XAM_BODY(__imp__XamNuiIdentityEnrollForSignIn, rex::xam::XamNuiFail_entry)
REX_XAM_BODY(__imp__XamIsNuiAutomationEnabled, rex::xam::XamNuiSuccess_entry)
REX_XAM_BODY(__imp__XamIsNatalPlaybackEnabled, rex::xam::XamNuiSuccess_entry)
