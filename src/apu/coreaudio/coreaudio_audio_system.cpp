// SPDX-License-Identifier: BSD-3-Clause
#include "apu/coreaudio/coreaudio_audio_system.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>

#include <rex/logging/log_category.h>

#include "apu/audio_telemetry.h"

namespace rex::apu::coreaudio {

SampleRing::SampleRing(u32 capacity)
    : buffer_(std::make_unique<f32[]>(std::bit_ceil(std::max(capacity, 2u)))),
      mask_(std::bit_ceil(std::max(capacity, 2u)) - 1) {}

u32 SampleRing::ReadAvailable() const {
  return static_cast<u32>(written_.load(std::memory_order_acquire) -
                          read_.load(std::memory_order_acquire));
}

u32 SampleRing::WriteAvailable() const {
  return Capacity() - ReadAvailable();
}

u32 SampleRing::Write(const f32* samples, u32 count) {
  const u64 w = written_.load(std::memory_order_relaxed);
  count = std::min(count, Capacity() - static_cast<u32>(w - read_.load(std::memory_order_acquire)));
  const u32 at = static_cast<u32>(w) & mask_;
  const u32 first = std::min(count, Capacity() - at);
  std::memcpy(buffer_.get() + at, samples, first * sizeof(f32));
  std::memcpy(buffer_.get(), samples + first, (count - first) * sizeof(f32));
  written_.store(w + count, std::memory_order_release);
  return count;
}

u32 SampleRing::Read(f32* out, u32 count) {
  const u64 r = read_.load(std::memory_order_relaxed);
  const u32 have =
      std::min(count, static_cast<u32>(written_.load(std::memory_order_acquire) - r));
  const u32 at = static_cast<u32>(r) & mask_;
  const u32 first = std::min(have, Capacity() - at);
  std::memcpy(out, buffer_.get() + at, first * sizeof(f32));
  std::memcpy(out + first, buffer_.get(), (have - first) * sizeof(f32));
  std::memset(out + have, 0, (count - have) * sizeof(f32));
  read_.store(r + have, std::memory_order_release);
  return have;
}

CoreAudioSystem::~CoreAudioSystem() {
  Stop();
}

void CoreAudioSystem::Start(u32 channels, AudioFill fill, u32 target_frames, u32 period_frames,
                            u32 max_target_frames) {
  Open(channels, std::move(fill), target_frames, period_frames, max_target_frames);
  feeder_ = std::thread([this] { Feed(); });
}

void CoreAudioSystem::Open(u32 channels, AudioFill fill, u32 target_frames, u32 period_frames,
                           u32 max_target_frames) {
  Stop();
  channels_ = channels;
  fill_ = std::move(fill);
  // The mix makes kAudioChannelSamples per period, so the feeder works in those chunks.
  target_frames = std::max(target_frames, kAudioChannelSamples);
  base_target_frames_ = target_frames;
  max_target_frames_ = std::max(max_target_frames, target_frames);
  target_frames_ = target_frames;
  ring_ = std::make_unique<SampleRing>(4 * (max_target_frames_ + kAudioChannelSamples) * channels);
  chunk_.assign(kAudioChannelSamples * channels, 0.0f);
  // Poll at half the device period: no wake-up signal from the render thread keeps it lock-free.
  poll_us_ = std::clamp<u32>(period_frames * 500'000u / kAudioSampleRate, 500u, 5000u);
  frames_rendered_ = 0;
  underruns_ = 0;
  seen_underruns_ = 0;
  quiet_since_ = 0;
  gain_ = 1.0f;
  hold_.fill(0.0f);
  paused_ = false;
  stop_ = false;
  while (ring_->ReadAvailable() < target_frames * channels_) {
    fill_(std::span<f32>(chunk_), channels_);
    ring_->Write(chunk_.data(), static_cast<u32>(chunk_.size()));
  }
}

void CoreAudioSystem::Stop() {
  if (!feeder_.joinable()) {
    return;
  }
  stop_ = true;
  feeder_.join();
  fill_ = nullptr;
  const RenderStats stats = GetStats();
  REXAPU_INFO("coreaudio: stopped after {} frames rendered, {} underruns", stats.frames_rendered,
              stats.underruns);
}

void CoreAudioSystem::Pump() {
  // Latency cannot run away: the feeder only ever tops up to the target, so a shrink just lets
  // the ring drain to the new depth.
  const u64 underruns = underruns_.load(std::memory_order_relaxed);
  const u64 rendered = frames_rendered_.load(std::memory_order_relaxed);
  u32 target = target_frames_.load(std::memory_order_relaxed);
  if (underruns != seen_underruns_) {
    seen_underruns_ = underruns;
    quiet_since_ = rendered;
    if (target < max_target_frames_) {
      target = std::min(target + kAudioChannelSamples, max_target_frames_);
      REXAPU_INFO("coreaudio: underrun, cushion grown to {} frames ({:.1f} ms)", target,
                  target * 1000.0 / kAudioSampleRate);
    }
  } else if (target > base_target_frames_ && rendered - quiet_since_ >= kShrinkAfterFrames) {
    quiet_since_ = rendered;
    target = std::max(target - kAudioChannelSamples, base_target_frames_);
  }
  target_frames_.store(target, std::memory_order_relaxed);
  while (ring_->ReadAvailable() < target * channels_ && ring_->WriteAvailable() >= chunk_.size()) {
    fill_(std::span<f32>(chunk_), channels_);
    ring_->Write(chunk_.data(), static_cast<u32>(chunk_.size()));
    telemetry::GetCounters().FramesPulled(kAudioChannelSamples);
  }
}

void CoreAudioSystem::Feed() {
  using Clock = std::chrono::steady_clock;
  auto window = Clock::now();
  u64 logged_frames = 0, logged_underruns = 0;
  while (!stop_.load(std::memory_order_relaxed)) {
    Pump();
    if (Clock::now() - window >= std::chrono::seconds(10)) {
      const RenderStats stats = GetStats();
      REXAPU_INFO(
          "coreaudio: 10 s: {} frames rendered, {} underruns, ring {:.1f} ms, target {} frames",
          stats.frames_rendered - logged_frames, stats.underruns - logged_underruns,
          stats.queued_frames * 1000.0 / kAudioSampleRate, stats.target_frames);
      logged_frames = stats.frames_rendered;
      logged_underruns = stats.underruns;
      window = Clock::now();
    }
    std::this_thread::sleep_for(std::chrono::microseconds(poll_us_));
  }
}

void CoreAudioSystem::Render(f32* out, u32 frames) noexcept {
  const u32 count = frames * channels_;
  if (paused_.load(std::memory_order_relaxed) || !ring_) {
    std::memset(out, 0, count * sizeof(f32));
    gain_ = 0.0f;  // fade back in on resume
    return;
  }
  const u32 have = ring_->Read(out, count) / channels_;
  if (have < frames) {
    underruns_.fetch_add(1, std::memory_order_relaxed);
  }
  if (have > 0) {
    std::memcpy(hold_.data(), out + (have - 1) * channels_, channels_ * sizeof(f32));
  }
  // No hard steps: an empty ring decays from the last real frame to silence, and audio that
  // returns ramps up from it.
  if (have < frames || gain_ < 1.0f) {
    constexpr f32 kStep = 1.0f / kFadeFrames;
    for (u32 i = 0; i < frames; ++i) {
      f32* frame = out + i * channels_;
      if (i < have) {
        gain_ = std::min(gain_ + kStep, 1.0f);
        if (gain_ < 1.0f) {
          for (u32 c = 0; c < channels_; ++c) {
            frame[c] *= gain_;
          }
        }
      } else {
        gain_ = std::max(gain_ - kStep, 0.0f);
        for (u32 c = 0; c < channels_; ++c) {
          frame[c] = hold_[c] * gain_;
        }
      }
    }
  }
  frames_rendered_.fetch_add(frames, std::memory_order_relaxed);
}

RenderStats CoreAudioSystem::GetStats() const {
  RenderStats stats;
  stats.frames_rendered = frames_rendered_.load(std::memory_order_relaxed);
  stats.underruns = underruns_.load(std::memory_order_relaxed);
  stats.queued_frames = ring_ && channels_ ? ring_->ReadAvailable() / channels_ : 0;
  stats.target_frames = target_frames_.load(std::memory_order_relaxed);
  return stats;
}

}  // namespace rex::apu::coreaudio
