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

void CoreAudioSystem::Start(u32 channels, AudioFill fill, u32 target_frames, u32 period_frames) {
  Stop();
  channels_ = channels;
  fill_ = std::move(fill);
  // The mix makes kAudioChannelSamples per period, so the feeder works in those chunks.
  target_frames = std::max(target_frames, kAudioChannelSamples);
  target_samples_ = target_frames * channels;
  ring_ = std::make_unique<SampleRing>(4 * (target_frames + kAudioChannelSamples) * channels);
  chunk_.assign(kAudioChannelSamples * channels, 0.0f);
  // Poll at half the device period: no wake-up signal from the render thread keeps it lock-free.
  poll_us_ = std::clamp<u32>(period_frames * 500'000u / kAudioSampleRate, 500u, 5000u);
  frames_rendered_ = 0;
  underruns_ = 0;
  paused_ = false;
  stop_ = false;
  while (ring_->ReadAvailable() < target_samples_) {
    fill_(std::span<f32>(chunk_), channels_);
    ring_->Write(chunk_.data(), static_cast<u32>(chunk_.size()));
  }
  feeder_ = std::thread([this] { Feed(); });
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

void CoreAudioSystem::Feed() {
  using Clock = std::chrono::steady_clock;
  auto window = Clock::now();
  u64 logged_frames = 0, logged_underruns = 0;
  while (!stop_.load(std::memory_order_relaxed)) {
    while (ring_->ReadAvailable() < target_samples_ && ring_->WriteAvailable() >= chunk_.size()) {
      fill_(std::span<f32>(chunk_), channels_);
      ring_->Write(chunk_.data(), static_cast<u32>(chunk_.size()));
      telemetry::GetCounters().FramesPulled(kAudioChannelSamples);
    }
    if (Clock::now() - window >= std::chrono::seconds(10)) {
      const RenderStats stats = GetStats();
      REXAPU_INFO("coreaudio: 10 s: {} frames rendered, {} underruns, ring {:.1f} ms",
                  stats.frames_rendered - logged_frames, stats.underruns - logged_underruns,
                  stats.queued_frames * 1000.0 / kAudioSampleRate);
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
    return;
  }
  if (ring_->Read(out, count) < count) {
    underruns_.fetch_add(1, std::memory_order_relaxed);
  }
  frames_rendered_.fetch_add(frames, std::memory_order_relaxed);
}

RenderStats CoreAudioSystem::GetStats() const {
  RenderStats stats;
  stats.frames_rendered = frames_rendered_.load(std::memory_order_relaxed);
  stats.underruns = underruns_.load(std::memory_order_relaxed);
  stats.queued_frames = ring_ && channels_ ? ring_->ReadAvailable() / channels_ : 0;
  return stats;
}

}  // namespace rex::apu::coreaudio
