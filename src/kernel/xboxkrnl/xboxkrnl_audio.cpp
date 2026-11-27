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
#include <chrono>

#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/logging/log_category.h>
#include "kernel/categories.h"
#include <rex/ppc/hook.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>

#include "kernel/apu.h"
#include <rex/kernel/thread_state.h>
#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace rex::kernel::xboxkrnl {
using namespace rex::kernel;

constexpr u32 kSpeakerAnalogSurround = 0x00000001;
constexpr u32 kSpeakerDigitalDolbyDigital = 0x00010000;
constexpr u32 kSurroundChannels = 6;

// Set/OverrideSpeakerConfig value; 0 = none set, report what the APU outputs.
static std::atomic<u32> speaker_config_override{0};

u32 XAudioGetSpeakerConfig_entry(MappedU32 config_ptr) {
  if (const u32 config = speaker_config_override.load()) {
    *config_ptr = config;
    return X_ERROR_SUCCESS;
  }
  kernel::APU* apu = kernel::GetCurrentState().GetAPU();
  if (apu && apu->GetOutputChannels() == kSurroundChannels) {
    *config_ptr = kSpeakerDigitalDolbyDigital | kSpeakerAnalogSurround;
  } else {
    *config_ptr = kSpeakerAnalogSurround;
  }
  return X_ERROR_SUCCESS;
}

u32 XAudioGetVoiceCategoryVolumeChangeMask_entry(MappedVoid driver_ptr, MappedU32 out_ptr) {
  REX_ASSERT((driver_ptr.GetGuestAddress() & 0xFFFF0000) == 0x41550000);

  rex::kernel::KernelThread::SleepFor(std::chrono::microseconds(1));

  *out_ptr = 0;
  return X_ERROR_SUCCESS;
}

u32 XAudioGetVoiceCategoryVolume_entry([[maybe_unused]] u32 unk, MappedF32 out_ptr) {
  *out_ptr = 1.0f;

  return X_ERROR_SUCCESS;
}

// Ducker settings are only stored and read back; the mixer has no ducking stage.
static std::atomic<u32> ducker_enabled{0};
static std::atomic<float> ducker_level{1.0f}, ducker_threshold{0}, ducker_attack{0},
    ducker_release{0}, ducker_hold{0};

u32 XAudioEnableDucker_entry(u32 enable) {
  ducker_enabled = enable ? 1 : 0;
  return X_ERROR_SUCCESS;
}

u32 XAudioIsDuckerEnabled_entry() {
  return ducker_enabled;
}

u32 XAudioSetSpeakerConfig_entry(u32 config) {
  speaker_config_override = config;
  return X_ERROR_SUCCESS;
}

u32 XAudioRegisterRenderDriverClient_entry(MappedU32 callback_ptr, MappedU32 driver_ptr) {
  REXKRNL_DEBUG("XAudioRegisterRenderDriverClient called! callback_ptr={:08X} driver_ptr={:08X}",
                callback_ptr.GetGuestAddress(), driver_ptr.GetGuestAddress());
  if (!callback_ptr) {
    return X_E_INVALIDARG;
  }

  u32 callback = callback_ptr[0];

  if (!callback) {
    return X_E_INVALIDARG;
  }
  u32 callback_arg = callback_ptr[1];

  kernel::APU* apu = kernel::GetCurrentState().GetAPU();
  if (!apu) {
    return X_STATUS_UNSUCCESSFUL;
  }
  auto index = apu->RegisterClient(callback, callback_arg);
  if (!index) {
    return kernel::ToXStatus(index.error());
  }
  *driver_ptr = 0x41550000 | (*index & 0x0000FFFF);
  return X_ERROR_SUCCESS;
}

u32 XAudioUnregisterRenderDriverClient_entry(MappedVoid driver_ptr) {
  REX_ASSERT((driver_ptr.GetGuestAddress() & 0xFFFF0000) == 0x41550000);

  kernel::APU* apu = kernel::GetCurrentState().GetAPU();
  if (!apu) {
    return X_ERROR_SUCCESS;
  }
  apu->UnregisterClient(driver_ptr.GetGuestAddress() & 0x0000FFFF);
  return X_ERROR_SUCCESS;
}

u32 XAudioSubmitRenderDriverFrame_entry(MappedVoid driver_ptr, MappedVoid samples_ptr) {
  REX_ASSERT((driver_ptr.GetGuestAddress() & 0xFFFF0000) == 0x41550000);

  if (kernel::GetCurrentState().audio_submit_logs < 10) {
    REXKRNL_DEBUG("XAudioSubmitRenderDriverFrame: driver={:08X} samples={:08X}",
                  driver_ptr.GetGuestAddress(), samples_ptr.GetGuestAddress());
    ++kernel::GetCurrentState().audio_submit_logs;
  }

  kernel::APU* apu = kernel::GetCurrentState().GetAPU();
  if (!apu) {
    return X_ERROR_SUCCESS;
  }
  apu->SubmitFrame(driver_ptr.GetGuestAddress() & 0x0000FFFF, samples_ptr.GetGuestAddress());

  return X_ERROR_SUCCESS;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__XAudioGetSpeakerConfig, rex::kernel::xboxkrnl::XAudioGetSpeakerConfig_entry)
REX_EXPORT(__imp__XAudioGetVoiceCategoryVolumeChangeMask,
           rex::kernel::xboxkrnl::XAudioGetVoiceCategoryVolumeChangeMask_entry)
REX_EXPORT(__imp__XAudioGetVoiceCategoryVolume,
           rex::kernel::xboxkrnl::XAudioGetVoiceCategoryVolume_entry)
REX_EXPORT(__imp__XAudioEnableDucker, rex::kernel::xboxkrnl::XAudioEnableDucker_entry)
REX_EXPORT(__imp__XAudioRegisterRenderDriverClient,
           rex::kernel::xboxkrnl::XAudioRegisterRenderDriverClient_entry)
REX_EXPORT(__imp__XAudioUnregisterRenderDriverClient,
           rex::kernel::xboxkrnl::XAudioUnregisterRenderDriverClient_entry)
REX_EXPORT(__imp__XAudioSubmitRenderDriverFrame,
           rex::kernel::xboxkrnl::XAudioSubmitRenderDriverFrame_entry)

REX_EXPORT_STUB_RETURN(__imp__XAudioRenderDriverInitialize, 0);
REX_EXPORT_STUB(__imp__XAudioRenderDriverLock);
REX_EXPORT_STUB_RETURN(__imp__XAudioSetVoiceCategoryVolume, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioBeginDigitalBypassMode, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XAudioEndDigitalBypassMode, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioSubmitDigitalPacket, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XAudioQueryDriverPerformance, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioGetRenderDriverThread, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioSuspendRenderDriverClients, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioUnregisterRenderDriverMECClient, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioCaptureRenderDriverFrame, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioGetUnderrunCount, 0);
REX_EXPORT_STUB_RETURN(__imp__XAudioSetProcessFrameCallback, 0);
REX_EXPORT(__imp__XAudioIsDuckerEnabled, rex::kernel::xboxkrnl::XAudioIsDuckerEnabled_entry)
REX_EXPORT(__imp__XAudioSetSpeakerConfig, rex::kernel::xboxkrnl::XAudioSetSpeakerConfig_entry)
REX_EXPORT(__imp__XAudioOverrideSpeakerConfig,
           rex::kernel::xboxkrnl::XAudioSetSpeakerConfig_entry)

// MEC (mic echo cancel) client: write handle 1, success; no audio is captured.
REX_HOOK_RAW(__imp__XAudioRegisterRenderDriverMECClient) {
  if (ctx.r4.u32) {
    *rex::memory::GuestPtr<rex::be_u32*>(base, ctx.r4.u32) = 1;
  }
  ctx.r3.u64 = 0;
}

// Ducker floats travel in f1 (BO2 compares f1 right after the Get call); r3 stays 0.
#define REX_DUCKER_FLOAT(Name, var)                                  \
  REX_HOOK_RAW(__imp__XAudioGet##Name) {                             \
    ctx.f1.f64 = rex::kernel::xboxkrnl::var.load();                  \
    ctx.r3.u64 = 0;                                                  \
  }                                                                  \
  REX_HOOK_RAW(__imp__XAudioSet##Name) {                             \
    rex::kernel::xboxkrnl::var = static_cast<float>(ctx.f1.f64);     \
    ctx.r3.u64 = 0;                                                  \
  }
REX_DUCKER_FLOAT(DuckerLevel, ducker_level)
REX_DUCKER_FLOAT(DuckerThreshold, ducker_threshold)
REX_DUCKER_FLOAT(DuckerAttackTime, ducker_attack)
REX_DUCKER_FLOAT(DuckerReleaseTime, ducker_release)
REX_DUCKER_FLOAT(DuckerHoldTime, ducker_hold)
#undef REX_DUCKER_FLOAT

// Frame counter: one tick per 256-sample frame at 48 kHz (fh1 checks that it advances).
REX_HOOK_RAW(__imp__XAudioGetRenderDriverTic) {
  using namespace std::chrono;
  const auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  ctx.r3.u64 = static_cast<u32>(ms * 48000 / 256 / 1000);
}
