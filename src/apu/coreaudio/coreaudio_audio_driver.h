// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        apu/coreaudio/coreaudio_audio_driver.h
 * @brief       The native CoreAudio output driver and the rexapu-coreaudio provider (Apple only)
 */

#pragma once

#include <atomic>
#include <span>

#include <AudioToolbox/AudioToolbox.h>

#include <rex/apu/audio_driver.h>
#include <rex/driver_context.h>
#include <rex/driver_module.h>
#include <rex/driver_registration.h>
#include <rex/platform.h>

#include "apu/coreaudio/coreaudio_audio_system.h"

namespace rex::apu::coreaudio {

/**
 * Plays through one output AudioUnit: DefaultOutput on macOS, RemoteIO on iOS. The render callback
 * only copies out of the CoreAudioSystem ring.
 */
class CoreAudioDriver final : public IAudioDriver {
 public:
  std::string_view GetName() const override;
  [[nodiscard]] Result<void> Initialize(IDriverContext& context) override;
  void Shutdown() override;

  [[nodiscard]] Result<u32> OpenDevice(u32 channels, AudioFill fill) override;
  void CloseDevice() override;
  bool IsDeviceLost() const override;

  /** Called by the session observers and the device listeners, off the audio thread. */
  void MarkLost(const char* why);
  CoreAudioSystem& GetSystem() { return system_; }
  u32 GetChannels() const { return channels_.load(); }

 private:
  static void OnUnitRunningChanged(void* user, AudioUnit unit, AudioUnitPropertyID property,
                                   AudioUnitScope scope, AudioUnitElement element);

  AudioUnit unit_ = nullptr;
  std::atomic<u32> channels_{0};
  std::atomic<bool> lost_{false};
  std::atomic<bool> closing_{false};
  bool running_listener_ = false;
  mutable u32 poll_divider_ = 0;
  CoreAudioSystem system_;
#if REX_PLATFORM_IOS
  void* observers_ = nullptr;  // NSArray of audio session notification tokens
#else
  bool listening_ = false;  // default output device listener
#endif
};

/** The module that registers the CoreAudio driver under the name "coreaudio". */
class CoreAudioProvider final : public IModule, public IDriverModule {
 public:
  REX_MODULE_SERVES(::rex::IDriverModule)

  std::string_view GetName() const override;
  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;
  IInterface* QueryInterface(std::string_view name, u32 version) override {
    return FindModuleInterface<IDriverModule>(*this, name, version);
  }
  std::span<const DriverRegistration> GetDrivers() const override;
};

}  // namespace rex::apu::coreaudio
