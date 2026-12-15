/**
 * @file        apu/audio_system.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <span>
#include <string>
#include <string_view>

#include <rex/apu/audio_driver.h>
#include <rex/platform.h>
#include <rex/platform/process.h>
#include <rex/module.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::apu {

inline constexpr bool kDefaultCreditPacer = false;

enum class AudioStreamID : u32 {};

/** One frame in host byte order, channels in the order FL, FR, C, LFE, SL, SR. */
using AudioFrame = std::span<const f32, kAudioFrameSamples>;

struct AudioStats {
  u32 open_streams = 0;
  u32 queued_frames = 0;
  u64 underruns = 0;  /**< Periods where an open stream had nothing queued. */
  u32 latency_us = 0; /**< Time from Submit to the device, averaged over the last second. */
};

class REX_APU_API AudioSettings final : public SettingOwner {
 public:
  AudioSettings();

  REX_SETTING(std::string, driver, "auto",
              "Audio driver: auto (coreaudio on Apple, sdl3 elsewhere; REX_APU_DRIVER overrides "
              "auto), coreaudio, sdl3 (or sdl), or none for silence in an app that does not "
              "require audio",
              kStartupOnly);
  REX_SETTING(bool, mute, false, "Mute the audio output");
  REX_SETTING(bool, mute_unfocused, false, "Mute while the window does not have focus");
  REX_SETTING(f64, gain, 1.0, "Output gain, 1 is unity", Range{0.0, 4.0});
  REX_SETTING(f64, center, 1.0, "Center level on a surround device", Range{0.0, 2.0});
  REX_SETTING(f64, surround, 1.0, "Surround level on a surround device", Range{0.0, 2.0});
  REX_SETTING(f64, lfe, 1.0, "LFE level on a surround device", Range{0.0, 2.0});
  REX_SETTING(f64, peak_limit, 0.0, "Silence a stream that stays above this peak, 0 is off",
              Range{0.0, 8.0});
  REX_SETTING(std::string, dump_wav, "",
              "Diagnostic: write the mix (stereo, before mute and gain) to this WAV file, even when "
              "muted; periods with a stream starved show as silence. Empty is off", kStartupOnly);
  REX_SETTING(u32, max_queued_frames, 8, "Frames a stream may queue", Range{4, 64}, kUntilLaunch);
  REX_SETTING(bool, credit_pacer, kDefaultCreditPacer,
              "Release guest audio callback credits on a device-independent 5.333 ms cadence",
              kUntilLaunch);
  REX_SETTING(u32, credit_target_depth, 6,
              "Queue depth at which the guest audio credit pacer pauses", Range{1, 64});
  REX_SETTING(u32, dispatch_hold_us, 4000,
              "Maximum time (microseconds) the audio worker waits for a stalled runnable guest "
              "audio feeder thread before running the next render callback; 0 disables",
              Range{0, 50000});
};

/**
 * Turns apu.driver into the driver names to load. "auto" takes REX_APU_DRIVER when set, else
 * coreaudio on Apple platforms and sdl3 elsewhere; "sdl" is sdl3. An explicit value wins over the
 * environment, so a tool that asks for none stays silent.
 */
inline std::string ResolveAudioDriver(std::string_view setting) {
  std::string name(setting);
  if (name.empty() || name == "auto") {
    name = rex::platform::GetEnvironmentValue("REX_APU_DRIVER").value_or("auto");
    if (name.empty() || name == "auto") {
      name = REX_PLATFORM_MAC ? "coreaudio" : "sdl3";
    }
  }
  return name == "sdl" ? "sdl3" : name;
}

/**
 * Mixes the open streams. For every period the device asks for, the mix takes one frame from every
 * open stream and applies the player's settings. A stream with nothing queued adds silence.
 *
 * A sample that is not finite becomes silence. With apu.peak_limit above 0, a stream whose peak
 * stays above it for two periods ramps to silence until a frame comes back under it.
 */
REX_DECLARE_INTERFACE(IAudioSystem, 1)
  static constexpr u32 kMaxStreams = 8;

  virtual AudioSettings& GetSettings() = 0;

  /**
   * @param on_frame_played Called on the mixing thread once for every frame the mix took from this
   *        stream. It must not block or call back into the system.
   *
   * @return The stream, or an error when kMaxStreams are open.
   */
  [[nodiscard]] virtual Result<AudioStreamID> OpenStream(
      MoveOnlyFunction<void()> on_frame_played) = 0;

  /**
   * Closes a stream. Queued frames are discarded. Returns after the stream's last callback.
   */
  virtual void CloseStream(AudioStreamID stream) = 0;

  /**
   * Queues a copy of a frame. Never waits for the device.
   *
   * @return Ok, or an error when the stream is unknown or holds max_queued_frames.
   */
  [[nodiscard]] virtual Result<void> Submit(AudioStreamID stream, AudioFrame frame) = 0;

  /**
   * Returns the channel count the device plays. It is fixed before any title launches. The count is
   * 6 or 2, and 2 with no driver.
   */
  virtual u32 GetOutputChannels() const = 0;

  /**
   * @return A snapshot of the audio counters.
   */
  virtual AudioStats GetStats() const = 0;

  /** Notifies the mix whether the window has focus. The UI system calls it. */
  virtual void SetFocused(bool focused) = 0;
};

}  // namespace rex::apu
