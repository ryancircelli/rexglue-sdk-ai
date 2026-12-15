// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        apu/coreaudio/coreaudio_audio_system.h
 * @brief       The device-independent half of the CoreAudio output: a lock-free ring between a
 *              feeder thread that runs the mix and the real-time render callback.
 */

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include <rex/apu/audio_driver.h>
#include <rex/types.h>

namespace rex::apu::coreaudio {

/**
 * Single-producer, single-consumer ring of interleaved samples. One thread writes, one reads; no
 * locks and no allocation after construction.
 */
class SampleRing {
 public:
  /** @param capacity Samples held, rounded up to a power of two. */
  explicit SampleRing(u32 capacity);

  u32 Capacity() const { return mask_ + 1; }
  u32 ReadAvailable() const;
  u32 WriteAvailable() const;

  /** Producer only. @return Samples written, at most WriteAvailable(). */
  u32 Write(const f32* samples, u32 count);

  /** Consumer only. Copies what is there and zero-fills the rest. @return Samples really read. */
  u32 Read(f32* out, u32 count);

 private:
  std::unique_ptr<f32[]> buffer_;
  u32 mask_;
  alignas(64) std::atomic<u64> written_{0};
  alignas(64) std::atomic<u64> read_{0};
};

struct RenderStats {
  u64 frames_rendered = 0;
  u64 underruns = 0;    /**< Render calls that found fewer frames than asked for. */
  u32 queued_frames = 0; /**< Frames waiting in the ring now. */
  u32 target_frames = 0; /**< Frames the feeder keeps queued now; grows after underruns. */
};

/**
 * Keeps the ring topped up to a target depth by calling the AudioFill on its own thread, and serves
 * Render from the ring. Render is safe in a real-time callback: atomics and memcpy only.
 */
class CoreAudioSystem {
 public:
  ~CoreAudioSystem();

  /** Rendered frames without an underrun before the target steps back toward its start. */
  static constexpr u64 kShrinkAfterFrames = 30ull * kAudioSampleRate;
  /** Frames a gain ramp takes, into silence on an underrun and back out on recovery. */
  static constexpr u32 kFadeFrames = 64;

  /**
   * Primes the ring and starts the feeder.
   *
   * @param target_frames Frames the feeder keeps queued; the latency the ring adds.
   * @param period_frames Frames the device pulls per render call, sets the feeder's poll rate.
   * @param max_target_frames Each underrun grows the target one mix chunk, up to this; 0 keeps it
   *        fixed. A clean kShrinkAfterFrames steps it back down.
   */
  void Start(u32 channels, AudioFill fill, u32 target_frames, u32 period_frames,
             u32 max_target_frames = 0);

  /** Start without the feeder thread: the caller runs Pump itself (tests on a virtual clock). */
  void Open(u32 channels, AudioFill fill, u32 target_frames, u32 period_frames,
            u32 max_target_frames = 0);

  /** One feeder pass: adapts the target to new underruns, then tops the ring up to it. */
  void Pump();

  /** Joins the feeder. Returns once the fill no longer runs. The device must already be stopped. */
  void Stop();

  /** While paused Render plays silence and leaves the ring alone, so the feeder idles. */
  void Pause() { paused_.store(true, std::memory_order_relaxed); }
  void Resume() { paused_.store(false, std::memory_order_relaxed); }
  bool IsRunning() const { return feeder_.joinable(); }

  /** Real-time safe. Writes frames * channels interleaved samples. */
  void Render(f32* out, u32 frames) noexcept;

  RenderStats GetStats() const;
  u32 GetChannels() const { return channels_; }

 private:
  void Feed();

  std::unique_ptr<SampleRing> ring_;
  AudioFill fill_;
  std::vector<f32> chunk_;
  u32 channels_ = 0;
  u32 base_target_frames_ = 0;
  u32 max_target_frames_ = 0;
  std::atomic<u32> target_frames_{0};
  u64 seen_underruns_ = 0;
  u64 quiet_since_ = 0;  // frames_rendered_ at the last target change or underrun
  // Render thread only: the output envelope and the last real frame it fades from.
  f32 gain_ = 1.0f;
  std::array<f32, kAudioFrameChannels> hold_{};
  u32 poll_us_ = 1000;
  std::thread feeder_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> paused_{false};
  std::atomic<u64> frames_rendered_{0};
  std::atomic<u64> underruns_{0};
};

}  // namespace rex::apu::coreaudio
