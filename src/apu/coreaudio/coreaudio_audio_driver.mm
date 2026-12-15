// SPDX-License-Identifier: BSD-3-Clause
#include "apu/coreaudio/coreaudio_audio_driver.h"

#include <algorithm>
#include <array>
#include <format>
#include <memory>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/platform.h>

#if REX_PLATFORM_IOS
#import <AVFoundation/AVFoundation.h>
#else
#include <CoreAudio/CoreAudio.h>
#endif

namespace rex::apu::coreaudio {

namespace {

std::unique_ptr<IDriver> CreateDriver() {
  return std::make_unique<CoreAudioDriver>();
}

constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kAudio, "coreaudio", {}, &CreateDriver}};

// The device period asked for: 256 frames, about 5.3 ms at 48 kHz.
constexpr u32 kPeriodFrames = 256;

#if REX_PLATFORM_IOS
constexpr u32 kIosCushionFrames = 1536;
#endif

Result<u32> Fail(const char* what, OSStatus status) {
  return Err<u32>(ErrorCategory::kPlatform, std::format("{} failed: OSStatus {}", what, status));
}

// Real-time thread: no locks, no allocation, no Objective-C.
OSStatus OnRender(void* user, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames,
                  AudioBufferList* data) {
  static_cast<CoreAudioDriver*>(user)->GetSystem().Render(static_cast<f32*>(data->mBuffers[0].mData),
                                                          frames);
  return noErr;
}

#if !REX_PLATFORM_IOS
template <typename T>
bool GetProperty(AudioObjectID object, AudioObjectPropertySelector selector,
                 AudioObjectPropertyScope scope, T& value) {
  const AudioObjectPropertyAddress address{selector, scope, kAudioObjectPropertyElementMain};
  UInt32 size = sizeof(T);
  return AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) == noErr;
}

AudioDeviceID DefaultOutputDevice() {
  AudioDeviceID device = kAudioObjectUnknown;
  GetProperty(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice,
              kAudioObjectPropertyScopeGlobal, device);
  return device;
}

u32 DeviceOutputChannels(AudioDeviceID device) {
  const AudioObjectPropertyAddress address{kAudioDevicePropertyStreamConfiguration,
                                           kAudioObjectPropertyScopeOutput,
                                           kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr || size == 0) {
    return 0;
  }
  alignas(AudioBufferList) std::array<std::byte, 256> inline_storage;
  std::vector<std::byte> heap_storage;
  std::byte* raw = inline_storage.data();
  if (size > inline_storage.size()) {
    heap_storage.resize(size);
    raw = heap_storage.data();
  }
  auto* list = reinterpret_cast<AudioBufferList*>(raw);
  if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, list) != noErr) {
    return 0;
  }
  u32 channels = 0;
  for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
    channels += list->mBuffers[i].mNumberChannels;
  }
  return channels;
}

// The surround mix needs a 6-channel device; anything smaller gets the stereo downmix.
u32 PlayableChannels(u32 wanted, AudioDeviceID device) {
  return wanted >= kAudioFrameChannels && DeviceOutputChannels(device) >= kAudioFrameChannels
             ? kAudioFrameChannels
             : 2;
}

const AudioObjectPropertyAddress kDefaultOutputAddress{kAudioHardwarePropertyDefaultOutputDevice,
                                                       kAudioObjectPropertyScopeGlobal,
                                                       kAudioObjectPropertyElementMain};

// The DefaultOutput unit follows a new default device by itself; reopen only when the new one
// needs a different channel count.
OSStatus OnDefaultDeviceChanged(AudioObjectID, UInt32, const AudioObjectPropertyAddress*,
                                void* user) {
  auto* driver = static_cast<CoreAudioDriver*>(user);
  const u32 open = driver->GetChannels();
  if (open != 0 && PlayableChannels(kAudioFrameChannels, DefaultOutputDevice()) != open) {
    driver->MarkLost("the default output device changed channel count");
  }
  return noErr;
}
#endif

}  // namespace

std::string_view CoreAudioDriver::GetName() const {
  return "coreaudio";
}

void CoreAudioDriver::MarkLost(const char* why) {
  if (!lost_.exchange(true, std::memory_order_acq_rel)) {
    REXAPU_INFO("coreaudio: {}", why);
  }
}

void CoreAudioDriver::OnUnitRunningChanged(void* user, AudioUnit unit, AudioUnitPropertyID,
                                           AudioUnitScope, AudioUnitElement) {
  auto* driver = static_cast<CoreAudioDriver*>(user);
  if (driver->closing_.load(std::memory_order_acquire)) {
    return;
  }
  UInt32 running = 1;
  UInt32 size = sizeof(running);
  if (AudioUnitGetProperty(unit, kAudioOutputUnitProperty_IsRunning, kAudioUnitScope_Global, 0,
                           &running, &size) == noErr &&
      running == 0) {
    driver->MarkLost("audio output unit stopped");
  }
}

Result<void> CoreAudioDriver::Initialize(IDriverContext&) {
  AudioComponentDescription description{};
  description.componentType = kAudioUnitType_Output;
#if REX_PLATFORM_IOS
  description.componentSubType = kAudioUnitSubType_RemoteIO;
#else
  description.componentSubType = kAudioUnitSubType_DefaultOutput;
#endif
  description.componentManufacturer = kAudioUnitManufacturer_Apple;
  if (!AudioComponentFindNext(nullptr, &description)) {
    return Err(ErrorCategory::kPlatform, "no CoreAudio output unit");
  }
#if REX_PLATFORM_IOS
  @autoreleasepool {
    NSNotificationCenter* center = [NSNotificationCenter defaultCenter];
    AVAudioSession* session = [AVAudioSession sharedInstance];
    CoreAudioDriver* driver = this;
    id interruption = [center
        addObserverForName:AVAudioSessionInterruptionNotification
                    object:session
                     queue:nil
                usingBlock:^(NSNotification* note) {
                  const auto type = static_cast<AVAudioSessionInterruptionType>(
                      [note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue]);
                  if (type == AVAudioSessionInterruptionTypeBegan) {
                    // Silence at once; the audio system reopens the unit once the session is free.
                    driver->system_.Pause();
                    driver->MarkLost("audio session interrupted");
                  }
                }];
    id route = [center addObserverForName:AVAudioSessionRouteChangeNotification
                                   object:session
                                    queue:nil
                               usingBlock:^(NSNotification* note) {
                                 REXAPU_INFO("coreaudio: route changed, reason {}",
                                             [note.userInfo[AVAudioSessionRouteChangeReasonKey]
                                                 unsignedIntegerValue]);
                               }];
    id reset = [center addObserverForName:AVAudioSessionMediaServicesWereResetNotification
                                   object:session
                                    queue:nil
                               usingBlock:^(NSNotification*) {
                                 driver->MarkLost("media services were reset");
                               }];
    // Built without ARC: the +1 from alloc is held until Shutdown releases it.
    observers_ = [[NSArray alloc] initWithObjects:interruption, route, reset, nil];
  }
#else
  listening_ = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &kDefaultOutputAddress,
                                              &OnDefaultDeviceChanged, this) == noErr;
#endif
  return Ok();
}

void CoreAudioDriver::Shutdown() {
  CloseDevice();
#if REX_PLATFORM_IOS
  if (observers_) {
    @autoreleasepool {
      NSArray* observers = static_cast<NSArray*>(observers_);
      for (id token in observers) {
        [[NSNotificationCenter defaultCenter] removeObserver:token];
      }
      [observers release];
      observers_ = nullptr;
      [[AVAudioSession sharedInstance]
            setActive:NO
          withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                error:nil];
    }
  }
#else
  if (listening_) {
    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &kDefaultOutputAddress,
                                      &OnDefaultDeviceChanged, this);
    listening_ = false;
  }
#endif
}

Result<u32> CoreAudioDriver::OpenDevice(u32 channels, AudioFill fill) {
  CloseDevice();
  u32 io_frames = kPeriodFrames;
  f64 device_latency_ms = 0;
#if REX_PLATFORM_IOS
  @autoreleasepool {
    AVAudioSession* session = [AVAudioSession sharedInstance];
    NSError* error = nil;
    if (![session setCategory:AVAudioSessionCategoryPlayback
                  withOptions:AVAudioSessionCategoryOptionMixWithOthers
                        error:&error]) {
      REXAPU_WARN("coreaudio: playback category not set, {}",
                  error.localizedDescription.UTF8String);
    }
    [session setPreferredSampleRate:kAudioSampleRate error:nil];
    [session setPreferredIOBufferDuration:static_cast<f64>(kPeriodFrames) / kAudioSampleRate
                                    error:nil];
    if (![session setActive:YES error:&error]) {
      return Err<u32>(ErrorCategory::kPlatform,
                      std::format("audio session did not activate: {}",
                                  error.localizedDescription.UTF8String));
    }
    io_frames = static_cast<u32>(session.IOBufferDuration * kAudioSampleRate + 0.5);
    device_latency_ms = session.outputLatency * 1000.0;
  }
  // RemoteIO plays stereo on every phone route; the audio system downmixes.
  (void)channels;
  const u32 playing = 2;
#else
  const u32 playing = PlayableChannels(channels, DefaultOutputDevice());
#endif

  AudioComponentDescription description{};
  description.componentType = kAudioUnitType_Output;
#if REX_PLATFORM_IOS
  description.componentSubType = kAudioUnitSubType_RemoteIO;
#else
  description.componentSubType = kAudioUnitSubType_DefaultOutput;
#endif
  description.componentManufacturer = kAudioUnitManufacturer_Apple;
  AudioComponent component = AudioComponentFindNext(nullptr, &description);
  if (!component) {
    return Err<u32>(ErrorCategory::kPlatform, "no CoreAudio output unit");
  }
  if (OSStatus status = AudioComponentInstanceNew(component, &unit_); status != noErr) {
    unit_ = nullptr;
    return Fail("AudioComponentInstanceNew", status);
  }

  AudioStreamBasicDescription format{};
  format.mSampleRate = kAudioSampleRate;
  format.mFormatID = kAudioFormatLinearPCM;
  format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  format.mChannelsPerFrame = playing;
  format.mBitsPerChannel = 32;
  format.mFramesPerPacket = 1;
  format.mBytesPerFrame = playing * sizeof(f32);
  format.mBytesPerPacket = format.mBytesPerFrame;
  AURenderCallbackStruct callback{&OnRender, this};
  OSStatus status = AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat,
                                         kAudioUnitScope_Input, 0, &format, sizeof(format));
  if (status != noErr) {
    CloseDevice();
    return Fail("setting the stream format", status);
  }
  status = AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback,
                                kAudioUnitScope_Input, 0, &callback, sizeof(callback));
  if (status != noErr) {
    CloseDevice();
    return Fail("setting the render callback", status);
  }
#if !REX_PLATFORM_IOS
  AudioDeviceID device = kAudioObjectUnknown;
  UInt32 size = sizeof(device);
  if (AudioUnitGetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice,
                           kAudioUnitScope_Global, 0, &device, &size) == noErr) {
    // A smaller device period is a per-process request; the HAL keeps the smallest asked for.
    const AudioObjectPropertyAddress address{kAudioDevicePropertyBufferFrameSize,
                                             kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    UInt32 frames = kPeriodFrames;
    AudioObjectSetPropertyData(device, &address, 0, nullptr, sizeof(frames), &frames);
    if (GetProperty(device, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal,
                    frames)) {
      io_frames = frames;
    }
    UInt32 latency = 0;
    if (GetProperty(device, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput,
                    latency)) {
      device_latency_ms = latency * 1000.0 / kAudioSampleRate;
    }
  }
#endif
  if (status = AudioUnitInitialize(unit_); status != noErr) {
    CloseDevice();
    return Fail("AudioUnitInitialize", status);
  }

#if REX_PLATFORM_IOS
  // Phones wake the feeder 10-25 ms late under thermal load. 1536 frames (32 ms) rides out a
  // 25 ms late wake with no underrun; anything longer grows the cushion to 2048 (42.7 ms).
  const u32 target = std::max(kIosCushionFrames, 2 * io_frames);
  const u32 max_target = target + 2 * kAudioChannelSamples;
#else
  const u32 target = 2 * std::max(io_frames, kPeriodFrames);
  const u32 max_target = target;
#endif
  system_.Start(playing, std::move(fill), target, io_frames, max_target);
  channels_ = playing;
  lost_.store(false, std::memory_order_release);
  closing_.store(false, std::memory_order_release);
  if (status = AudioOutputUnitStart(unit_); status != noErr) {
    CloseDevice();
    return Fail("AudioOutputUnitStart", status);
  }
  running_listener_ =
      AudioUnitAddPropertyListener(unit_, kAudioOutputUnitProperty_IsRunning,
                                   &CoreAudioDriver::OnUnitRunningChanged, this) == noErr;
  poll_divider_ = 0;
  REXAPU_INFO("coreaudio: {} channels, device period {} frames, ring {} frames, latency {:.1f} ms",
              playing, io_frames, target,
              (target + io_frames) * 1000.0 / kAudioSampleRate + device_latency_ms);
  return playing;
}

void CoreAudioDriver::CloseDevice() {
  closing_.store(true, std::memory_order_release);
  if (unit_) {
    if (running_listener_) {
      AudioUnitRemovePropertyListenerWithUserData(unit_, kAudioOutputUnitProperty_IsRunning,
                                                  &CoreAudioDriver::OnUnitRunningChanged, this);
      running_listener_ = false;
    }
    // Stop returns after the last render callback.
    AudioOutputUnitStop(unit_);
    AudioUnitUninitialize(unit_);
    AudioComponentInstanceDispose(unit_);
    unit_ = nullptr;
  }
  system_.Stop();
  channels_ = 0;
  poll_divider_ = 0;
  closing_.store(false, std::memory_order_release);
}

bool CoreAudioDriver::IsDeviceLost() const {
  if (!unit_) {
    return false;
  }
  if (lost_.load(std::memory_order_acquire)) {
    return true;
  }
  // When the IsRunning property listener is active, stops are pushed immediately; keep only a
  // low-frequency (~1 Hz) fallback query instead of polling CoreAudio at 50 Hz.
  if (running_listener_ && (++poll_divider_ < 20)) {
    return false;
  }
  poll_divider_ = 0;
  // Catches a unit the system stopped on its own, for example across a route change.
  UInt32 running = 1;
  UInt32 size = sizeof(running);
  return AudioUnitGetProperty(unit_, kAudioOutputUnitProperty_IsRunning, kAudioUnitScope_Global,
                              0, &running, &size) == noErr &&
         running == 0;
}

std::string_view CoreAudioProvider::GetName() const {
  return "rexapu-coreaudio";
}

Result<void> CoreAudioProvider::Connect(IInterfaceFactory&) {
  rex::memory::SetTagName(rex::apu::kAPU, "APU");
  return Ok();
}

void CoreAudioProvider::Disconnect() {}

Result<void> CoreAudioProvider::Init() {
  return Ok();
}

void CoreAudioProvider::Shutdown() {}

std::span<const DriverRegistration> CoreAudioProvider::GetDrivers() const {
  return kDrivers;
}

}  // namespace rex::apu::coreaudio

REX_DECLARE_MODULE(rex::apu::coreaudio::CoreAudioProvider)
