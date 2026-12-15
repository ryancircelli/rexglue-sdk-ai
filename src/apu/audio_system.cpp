#include "apu/audio_system.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#include <rex/apu/audio_driver.h>
#include <rex/logging/log_category.h>
#include <rex/utility.h>
#include <rex/platform/process.h>

#include "apu/mix.h"
#include "apu/audio_telemetry.h"

namespace rex::apu {

namespace {

/** REX_AUDIO_MUTE (the old name) or REX_APU_MUTE set to a true value forces silence, whatever the setting says. */
bool EnvMute() {
  static const bool forced = [] {
    for (const char* name : {"REX_AUDIO_MUTE", "REX_APU_MUTE"}) {
      if (auto v = rex::platform::GetEnvironmentValue(name)) {
        if (*v == "1" || *v == "true" || *v == "TRUE" || *v == "True" || *v == "yes" || *v == "on") {
          return true;
        }
      }
    }
    return false;
  }();
  return forced;
}

using Clock = std::chrono::steady_clock;

constexpr auto kPeriod = std::chrono::nanoseconds(1'000'000'000LL * rex::apu::kAudioChannelSamples /
                                                  rex::apu::kAudioSampleRate);
constexpr u32 kReopenPeriods = 188;
// 50 ms watchdog cadence (20 Hz instead of 50 Hz): CoreAudio also notifies immediately on stop.
constexpr auto kDeviceWatch = std::chrono::milliseconds(50);

struct QueuedFrame {
  alignas(16) std::array<f32, rex::apu::kAudioFrameSamples> samples;
  Clock::time_point submitted;
};

/** Pre-allocated circular frame queue: zero per-frame heap allocations on Submit/Pop. */
struct FrameRing {
  std::vector<QueuedFrame> storage;
  u32 head = 0;
  u32 count = 0;

  void Reserve(u32 capacity) {
    if (storage.size() >= capacity) {
      return;
    }
    std::vector<QueuedFrame> grown(capacity);
    const u32 old_cap = static_cast<u32>(storage.size());
    for (u32 i = 0; i < count; ++i) {
      grown[i] = storage[(head + i) % old_cap];
    }
    storage = std::move(grown);
    head = 0;
  }

  u32 Size() const { return count; }
  bool Empty() const { return count == 0; }
  void Clear() {
    head = 0;
    count = 0;
  }

  QueuedFrame& PushSlot() {
    const u32 cap = static_cast<u32>(storage.size());
    const u32 tail = (head + count) % cap;
    ++count;
    return storage[tail];
  }

  const QueuedFrame& Front() const { return storage[head]; }

  void PopFront() {
    const u32 cap = static_cast<u32>(storage.size());
    head = (head + 1 == cap) ? 0 : head + 1;
    --count;
  }
};

struct Slot {
  bool open = false;
  u32 generation = 0;
  FrameRing queue;
  MoveOnlyFunction<void()> on_frame_played;
};

struct FastStreamGuard {
  f32 applied = 1.0f;
  u32 over_periods = 0;
  bool silenced = false;

  void Apply(std::span<f32, rex::apu::kAudioFrameSamples> frame, f64 peak_limit) {
    f32 peak = 0.0f;
    if (!detail::ScanFramePeakAndFiniteFast(frame.data(), frame.size(), peak)) {
      std::memset(frame.data(), 0, frame.size() * sizeof(f32));
      over_periods = kPeakPeriods;
      silenced = true;
      applied = 0.0f;
      return;
    }
    if (peak_limit > 0.0 && peak > static_cast<f32>(peak_limit)) {
      if (++over_periods >= kPeakPeriods) {
        silenced = true;
      }
    } else {
      over_periods = 0;
      silenced = false;
    }
    const f32 target = silenced ? 0.0f : 1.0f;
    if (applied != 1.0f || target != 1.0f) {
      const f32 step = (target - applied) / static_cast<f32>(rex::apu::kAudioChannelSamples);
      constexpr size_t kChSamples = rex::apu::kAudioChannelSamples;
#if defined(__aarch64__) || defined(_M_ARM64)
      const float32x4_t v_step4 = vdupq_n_f32(step * 4.0f);
      const float32x4_t v_init = {applied, applied + step, applied + 2.0f * step,
                                  applied + 3.0f * step};
      for (size_t ch = 0; ch < rex::apu::kAudioFrameChannels; ++ch) {
        f32* dst = frame.data() + ch * kChSamples;
        float32x4_t v_lvl = v_init;
        size_t n = 0;
        for (; n + 4 <= kChSamples; n += 4) {
          vst1q_f32(dst + n, vmulq_f32(vld1q_f32(dst + n), v_lvl));
          v_lvl = vaddq_f32(v_lvl, v_step4);
        }
        f32 level = applied + static_cast<f32>(n) * step;
        for (; n < kChSamples; ++n) {
          dst[n] *= level;
          level += step;
        }
      }
#else
      for (size_t ch = 0; ch < rex::apu::kAudioFrameChannels; ++ch) {
        f32* dst = frame.data() + ch * kChSamples;
        f32 level = applied;
        for (size_t n = 0; n < kChSamples; ++n) {
          dst[n] *= level;
          level += step;
        }
      }
#endif
    }
    applied = target;
  }
};

struct MixSlot {
  u32 generation = 0;
  FastStreamGuard guard;
};

struct DumpBlock {
  std::array<f32, 2 * rex::apu::kAudioChannelSamples> samples{};
  u64 starved = 0;
};

}  // namespace

namespace detail {

bool ScanFramePeakAndFiniteFast(const f32* samples, size_t count, f32& out_peak) {
  f32 peak = 0.0f;
  size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
  const uint32x4_t exp_mask = vdupq_n_u32(0x7F800000u);
  uint32x4_t non_finite = vdupq_n_u32(0);
  float32x4_t peak0 = vdupq_n_f32(0.0f);
  float32x4_t peak1 = vdupq_n_f32(0.0f);
  float32x4_t peak2 = vdupq_n_f32(0.0f);
  float32x4_t peak3 = vdupq_n_f32(0.0f);
  for (; i + 16 <= count; i += 16) {
    const float32x4_t v0 = vld1q_f32(samples + i);
    const float32x4_t v1 = vld1q_f32(samples + i + 4);
    const float32x4_t v2 = vld1q_f32(samples + i + 8);
    const float32x4_t v3 = vld1q_f32(samples + i + 12);
    const uint32x4_t nf0 = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(v0), exp_mask), exp_mask);
    const uint32x4_t nf1 = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(v1), exp_mask), exp_mask);
    const uint32x4_t nf2 = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(v2), exp_mask), exp_mask);
    const uint32x4_t nf3 = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(v3), exp_mask), exp_mask);
    non_finite = vorrq_u32(non_finite, vorrq_u32(vorrq_u32(nf0, nf1), vorrq_u32(nf2, nf3)));
    peak0 = vmaxq_f32(peak0, vabsq_f32(v0));
    peak1 = vmaxq_f32(peak1, vabsq_f32(v1));
    peak2 = vmaxq_f32(peak2, vabsq_f32(v2));
    peak3 = vmaxq_f32(peak3, vabsq_f32(v3));
  }
  if (vmaxvq_u32(non_finite) != 0) {
    out_peak = 0.0f;
    return false;
  }
  peak = vmaxvq_f32(vmaxq_f32(vmaxq_f32(peak0, peak1), vmaxq_f32(peak2, peak3)));
#endif
  for (; i < count; ++i) {
    const f32 sample = samples[i];
    if (!std::isfinite(sample)) {
      out_peak = 0.0f;
      return false;
    }
    peak = std::max(peak, std::fabs(sample));
  }
  out_peak = peak;
  return true;
}

void AccumulatePlanarFast(f32* dst, const f32* src, size_t count) {
  size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
  for (; i + 16 <= count; i += 16) {
    vst1q_f32(dst + i, vaddq_f32(vld1q_f32(dst + i), vld1q_f32(src + i)));
    vst1q_f32(dst + i + 4, vaddq_f32(vld1q_f32(dst + i + 4), vld1q_f32(src + i + 4)));
    vst1q_f32(dst + i + 8, vaddq_f32(vld1q_f32(dst + i + 8), vld1q_f32(src + i + 8)));
    vst1q_f32(dst + i + 12, vaddq_f32(vld1q_f32(dst + i + 12), vld1q_f32(src + i + 12)));
  }
  for (; i + 4 <= count; i += 4) {
    vst1q_f32(dst + i, vaddq_f32(vld1q_f32(dst + i), vld1q_f32(src + i)));
  }
#endif
  for (; i < count; ++i) {
    dst[i] += src[i];
  }
}

void MixStereoFast(f32* output, const f32* planar, size_t count, f32 center, f32 surround, f32 lfe,
                   f32 scale, f32 gain) {
  const f32* fl = planar;
  const f32* fr = planar + count;
  const f32* fc = planar + 2 * count;
  const f32* lf = planar + 3 * count;
  const f32* bl = planar + 4 * count;
  const f32* br = planar + 5 * count;
  const f32 total_scale = scale * gain;
  size_t n = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
  const float32x4_t v_center = vdupq_n_f32(center);
  const float32x4_t v_surround = vdupq_n_f32(surround);
  const float32x4_t v_scale = vdupq_n_f32(total_scale);
  const float32x4_t v_neg1 = vdupq_n_f32(-1.0f);
  const float32x4_t v_pos1 = vdupq_n_f32(1.0f);
  if (lfe == 0.0f) {
    for (; n + 4 <= count; n += 4) {
      const float32x4_t mid = vmulq_f32(vld1q_f32(fc + n), v_center);
      const float32x4_t left = vmulq_f32(
          vaddq_f32(vaddq_f32(vld1q_f32(fl + n), mid), vmulq_f32(vld1q_f32(bl + n), v_surround)),
          v_scale);
      const float32x4_t right = vmulq_f32(
          vaddq_f32(vaddq_f32(vld1q_f32(fr + n), mid), vmulq_f32(vld1q_f32(br + n), v_surround)),
          v_scale);
      float32x4x2_t pair;
      pair.val[0] = vminq_f32(vmaxq_f32(left, v_neg1), v_pos1);
      pair.val[1] = vminq_f32(vmaxq_f32(right, v_neg1), v_pos1);
      vst2q_f32(output + n * 2, pair);
    }
  } else {
    const float32x4_t v_lfe = vdupq_n_f32(lfe);
    for (; n + 4 <= count; n += 4) {
      const float32x4_t mid = vaddq_f32(vmulq_f32(vld1q_f32(fc + n), v_center),
                                        vmulq_f32(vld1q_f32(lf + n), v_lfe));
      const float32x4_t left = vmulq_f32(
          vaddq_f32(vaddq_f32(vld1q_f32(fl + n), mid), vmulq_f32(vld1q_f32(bl + n), v_surround)),
          v_scale);
      const float32x4_t right = vmulq_f32(
          vaddq_f32(vaddq_f32(vld1q_f32(fr + n), mid), vmulq_f32(vld1q_f32(br + n), v_surround)),
          v_scale);
      float32x4x2_t pair;
      pair.val[0] = vminq_f32(vmaxq_f32(left, v_neg1), v_pos1);
      pair.val[1] = vminq_f32(vmaxq_f32(right, v_neg1), v_pos1);
      vst2q_f32(output + n * 2, pair);
    }
  }
#endif
  for (; n < count; ++n) {
    const f32 mid = fc[n] * center + lf[n] * lfe;
    const f32 left = (fl[n] + mid + bl[n] * surround) * total_scale;
    const f32 right = (fr[n] + mid + br[n] * surround) * total_scale;
    output[n * 2] = std::clamp(left, -1.0f, 1.0f);
    output[n * 2 + 1] = std::clamp(right, -1.0f, 1.0f);
  }
}

void MixSurroundFast(f32* output, const f32* planar, size_t count, f32 center, f32 surround,
                     f32 lfe, f32 gain) {
  const f32 level[6] = {gain, gain, center * gain, lfe * gain, surround * gain, surround * gain};
  size_t n = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
  const f32* c0_p = planar;
  const f32* c1_p = planar + count;
  const f32* c2_p = planar + 2 * count;
  const f32* c3_p = planar + 3 * count;
  const f32* c4_p = planar + 4 * count;
  const f32* c5_p = planar + 5 * count;
  const float32x4_t w0 = vdupq_n_f32(level[0]);
  const float32x4_t w1 = vdupq_n_f32(level[1]);
  const float32x4_t w2 = vdupq_n_f32(level[2]);
  const float32x4_t w3 = vdupq_n_f32(level[3]);
  const float32x4_t w4 = vdupq_n_f32(level[4]);
  const float32x4_t w5 = vdupq_n_f32(level[5]);
  const float32x4_t v_neg1 = vdupq_n_f32(-1.0f);
  const float32x4_t v_pos1 = vdupq_n_f32(1.0f);
  for (; n + 4 <= count; n += 4) {
    const float32x4_t c0 = vminq_f32(vmaxq_f32(vmulq_f32(vld1q_f32(c0_p + n), w0), v_neg1), v_pos1);
    const float32x4_t c1 = vminq_f32(vmaxq_f32(vmulq_f32(vld1q_f32(c1_p + n), w1), v_neg1), v_pos1);
    const float32x4_t c2 = vminq_f32(vmaxq_f32(vmulq_f32(vld1q_f32(c2_p + n), w2), v_neg1), v_pos1);
    const float32x4_t c3 = vminq_f32(vmaxq_f32(vmulq_f32(vld1q_f32(c3_p + n), w3), v_neg1), v_pos1);
    const float32x4_t c4 = vminq_f32(vmaxq_f32(vmulq_f32(vld1q_f32(c4_p + n), w4), v_neg1), v_pos1);
    const float32x4_t c5 = vminq_f32(vmaxq_f32(vmulq_f32(vld1q_f32(c5_p + n), w5), v_neg1), v_pos1);
    uint64x2x3_t lo;
    lo.val[0] = vreinterpretq_u64_f32(vzip1q_f32(c0, c1));
    lo.val[1] = vreinterpretq_u64_f32(vzip1q_f32(c2, c3));
    lo.val[2] = vreinterpretq_u64_f32(vzip1q_f32(c4, c5));
    vst3q_u64(reinterpret_cast<uint64_t*>(output + n * 6), lo);
    uint64x2x3_t hi;
    hi.val[0] = vreinterpretq_u64_f32(vzip2q_f32(c0, c1));
    hi.val[1] = vreinterpretq_u64_f32(vzip2q_f32(c2, c3));
    hi.val[2] = vreinterpretq_u64_f32(vzip2q_f32(c4, c5));
    vst3q_u64(reinterpret_cast<uint64_t*>(output + (n + 2) * 6), hi);
  }
#endif
  for (; n < count; ++n) {
    for (size_t ch = 0; ch < 6; ++ch) {
      output[n * 6 + ch] = std::clamp(planar[ch * count + n] * level[ch], -1.0f, 1.0f);
    }
  }
}

void RampGainFast(f32* planar, size_t count, f32 from, f32 to) {
  const f32 step = (to - from) / static_cast<f32>(count);
#if defined(__aarch64__) || defined(_M_ARM64)
  const float32x4_t v_step4 = vdupq_n_f32(step * 4.0f);
  const float32x4_t v_init = {from + step, from + 2.0f * step, from + 3.0f * step,
                              from + 4.0f * step};
  for (size_t ch = 0; ch < 6; ++ch) {
    f32* samples = planar + ch * count;
    float32x4_t v_lvl = v_init;
    size_t n = 0;
    for (; n + 4 <= count; n += 4) {
      vst1q_f32(samples + n, vmulq_f32(vld1q_f32(samples + n), v_lvl));
      v_lvl = vaddq_f32(v_lvl, v_step4);
    }
    f32 level = from + static_cast<f32>(n) * step;
    for (; n < count; ++n) {
      level += step;
      samples[n] *= level;
    }
  }
#else
  for (size_t ch = 0; ch < 6; ++ch) {
    f32* samples = planar + ch * count;
    f32 level = from;
    for (size_t n = 0; n < count; ++n) {
      level += step;
      samples[n] *= level;
    }
  }
#endif
}

}  // namespace detail

struct AudioSystem::State {
  rex::apu::IAudioDriver* driver = nullptr;
  std::atomic<bool> focused{true};

  mutable std::mutex mutex;
  std::array<Slot, kMaxStreams> slots;
  u32 next_generation = 1;

  std::thread thread;
  std::mutex wake_mutex;
  std::condition_variable wake;
  bool stop = false;

  std::atomic<u32> channels{2};
  std::atomic<u64> underruns{0};
  std::atomic<u32> latency_us{0};

  std::mutex mix_mutex;
  alignas(16) std::array<QueuedFrame, kMaxStreams> taken{};
  alignas(16) std::array<f32, rex::apu::kAudioFrameSamples> planar{};
  alignas(16) std::array<f32, rex::apu::kAudioFrameSamples> out{};
  u32 out_samples = 0;
  u32 out_pos = 0;
  u32 out_channels = 0;
  bool pad = false;
  MoveOnlyFunction<void(u32, f32*)> mix_period;

  std::array<MixSlot, kMaxStreams> mix_slots;
  f32 master_applied = 1.0f;
  bool device_open = false;
  bool reopen_failed = false;
  u32 reopen_wait = 0;
  u64 latency_sum_us = 0;
  u64 latency_count = 0;
  Clock::time_point latency_window = Clock::now();

  // apu.dump_wav: float stereo WAV; header sizes refreshed every second so a killed game leaves a valid file.
  std::FILE* dump = nullptr;
  std::thread dump_thread;
  std::atomic<u64> dump_write{0}, dump_read{0};
  std::atomic<bool> dump_stop{false};
  std::array<DumpBlock, 32> dump_ring{};
  u64 dump_frames = 0;
  u64 dump_starved = 0;
  u64 starved = 0, periods = 0, starved_logged_at = 0, periods_logged_at = 0;
  Clock::time_point audio_stats_window = Clock::now();
};

namespace {

void WriteWavHeader(std::FILE* f, u64 frames) {
  const u32 data = static_cast<u32>(std::min<u64>(frames * 8, 0xFFFFFFF0u));
  const u32 rate = rex::apu::kAudioSampleRate;
  auto u32le = [f](u32 v) { const unsigned char b[4] = {u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24)}; std::fwrite(b, 1, 4, f); };
  auto u16le = [f](u16 v) { const unsigned char b[2] = {u8(v), u8(v >> 8)}; std::fwrite(b, 1, 2, f); };
  std::fseek(f, 0, SEEK_SET);
  std::fwrite("RIFF", 1, 4, f); u32le(36 + data); std::fwrite("WAVEfmt ", 1, 8, f);
  u32le(16); u16le(3); u16le(2); u32le(rate); u32le(rate * 8); u16le(8); u16le(32);
  std::fwrite("data", 1, 4, f); u32le(data);
  std::fseek(f, 0, SEEK_END);
}

}  // namespace

rex::apu::AudioSettings::AudioSettings() : SettingOwner("apu") {}

AudioSystem::AudioSystem() : state_(std::make_unique<State>()) {}

AudioSystem::~AudioSystem() {
  Stop();
}

void AudioSystem::SetFocused(bool focused) {
  state_->focused = focused;
}

Result<rex::apu::AudioStreamID> AudioSystem::OpenStream(MoveOnlyFunction<void()> on_frame_played) {
  std::lock_guard lock(state_->mutex);
  for (u32 i = 0; i < kMaxStreams; ++i) {
    Slot& slot = state_->slots[i];
    if (slot.open) {
      continue;
    }
    slot.open = true;
    slot.generation = state_->next_generation++;
    slot.queue.Reserve(settings_.max_queued_frames.Get());
    slot.queue.Clear();
    slot.on_frame_played = std::move(on_frame_played);
    return rex::apu::AudioStreamID(i + 1);
  }
  return Err<rex::apu::AudioStreamID>(ErrorCategory::kRuntime, "all audio streams are open");
}

void AudioSystem::CloseStream(rex::apu::AudioStreamID stream) {
  const u32 index = static_cast<u32>(stream);
  if (index == 0 || index > kMaxStreams) {
    return;
  }
  std::lock_guard lock(state_->mutex);
  Slot& slot = state_->slots[index - 1];
  slot.open = false;
  slot.queue.Clear();
  slot.on_frame_played = nullptr;
}

Result<void> AudioSystem::Submit(rex::apu::AudioStreamID stream, rex::apu::AudioFrame frame) {
  const u32 index = static_cast<u32>(stream);
  if (index == 0 || index > kMaxStreams) {
    return Err(ErrorCategory::kNotFound, "unknown audio stream");
  }
  const u32 max_queued = settings_.max_queued_frames.Get();
  std::lock_guard lock(state_->mutex);
  Slot& slot = state_->slots[index - 1];
  if (!slot.open) {
    return Err(ErrorCategory::kNotFound, "unknown audio stream");
  }
  if (slot.queue.Size() >= max_queued) {
    return Err(ErrorCategory::kRuntime, "audio stream queue is full");
  }
  slot.queue.Reserve(max_queued);
  QueuedFrame& queued = slot.queue.PushSlot();
  std::memcpy(queued.samples.data(), frame.data(), sizeof(queued.samples));
  queued.submitted = Clock::now();
  return Ok();
}

u32 AudioSystem::GetOutputChannels() const {
  return state_->channels.load();
}

rex::apu::AudioStats AudioSystem::GetStats() const {
  rex::apu::AudioStats stats;
  {
    std::lock_guard lock(state_->mutex);
    for (const Slot& slot : state_->slots) {
      if (!slot.open) {
        continue;
      }
      ++stats.open_streams;
      stats.queued_frames += slot.queue.Size();
    }
  }
  stats.underruns = state_->underruns.load();
  stats.latency_us = state_->latency_us.load();
  return stats;
}

Result<void> AudioSystem::Start(rex::apu::IAudioDriver* device) {
  State& s = *state_;
  if (s.thread.joinable()) {
    return Err(ErrorCategory::kRuntime, "audio system already started");
  }
  s.driver = device;
  s.stop = false;
  s.device_open = false;
  s.reopen_wait = 0;
  s.reopen_failed = false;
  s.channels = 2;
  s.out_samples = 0;
  s.out_pos = 0;
  s.out_channels = 0;

  if (const std::string path = settings_.dump_wav.Get(); !path.empty() && !s.dump) {
    if ((s.dump = std::fopen(path.c_str(), "wb"))) {
      WriteWavHeader(s.dump, 0);
      REXAPU_INFO("audio mix written to {}", path);
    } else {
      REXAPU_WARN("audio dump {} did not open", path);
    }
  }
  if (s.dump) {
    s.dump_stop = false;
    s.dump_write = s.dump_read = 0;
    s.dump_thread = std::thread([&s] {
      auto last_header = Clock::now();
      for (;;) {
        const u64 read = s.dump_read.load(std::memory_order_relaxed);
        if (read != s.dump_write.load(std::memory_order_acquire)) {
          const DumpBlock& block = s.dump_ring[read % s.dump_ring.size()];
          std::fwrite(block.samples.data(), sizeof(f32), block.samples.size(), s.dump);
          s.dump_frames += rex::apu::kAudioChannelSamples;
          s.dump_starved += block.starved;
          s.dump_read.store(read + 1, std::memory_order_release);
          if (Clock::now() - last_header >= std::chrono::seconds(1)) {
            WriteWavHeader(s.dump, s.dump_frames);
            std::fflush(s.dump);
            last_header = Clock::now();
          }
        } else if (s.dump_stop) {
          break;
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
      }
      WriteWavHeader(s.dump, s.dump_frames);
      std::fclose(s.dump);
      s.dump = nullptr;
      REXAPU_INFO("audio dump closed: {:.1f} s, {} stream periods starved",
                  f64(s.dump_frames) / rex::apu::kAudioSampleRate, s.dump_starved);
    });
  }

  s.mix_period = [this](u32 out_channels, f32* direct_dst) {
    State& s = *state_;
    const auto now = Clock::now();
    std::array<bool, kMaxStreams> have{};
    std::array<u32, kMaxStreams> generations{};
    {
      std::lock_guard lock(s.mutex);
      for (u32 i = 0; i < kMaxStreams; ++i) {
        Slot& slot = s.slots[i];
        if (!slot.open) {
          continue;
        }
        generations[i] = slot.generation;
        if (slot.queue.Empty()) {
          s.underruns.fetch_add(1, std::memory_order_relaxed);
          s.pad = true;
          continue;
        }
        const QueuedFrame& front = slot.queue.Front();
        std::memcpy(s.taken[i].samples.data(), front.samples.data(), sizeof(front.samples));
        s.taken[i].submitted = front.submitted;
        slot.queue.PopFront();
        have[i] = true;
        s.latency_sum_us += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - s.taken[i].submitted)
                .count());
        ++s.latency_count;
        if (slot.on_frame_played) {
          slot.on_frame_played();
        }
      }
      if (now - s.latency_window >= std::chrono::seconds(1)) {
        s.latency_us = s.latency_count ? static_cast<u32>(s.latency_sum_us / s.latency_count) : 0;
        s.latency_sum_us = 0;
        s.latency_count = 0;
        s.latency_window = now;
      }
    }

    const f64 limit = settings_.peak_limit.Get();
    u32 active_count = 0;
    u32 first_active = 0;
    for (u32 i = 0; i < kMaxStreams; ++i) {
      MixSlot& slot = s.mix_slots[i];
      if (generations[i] == 0) {
        slot = MixSlot{};
        continue;
      }
      if (slot.generation != generations[i]) {
        slot = MixSlot{};
        slot.generation = generations[i];
      }
      if (!have[i]) {
        continue;
      }
      slot.guard.Apply(s.taken[i].samples, limit);
      if (active_count == 0) {
        first_active = i;
      } else if (active_count == 1) {
        std::memcpy(s.planar.data(), s.taken[first_active].samples.data(), sizeof(s.planar));
        detail::AccumulatePlanarFast(s.planar.data(), s.taken[i].samples.data(),
                                     rex::apu::kAudioFrameSamples);
      } else {
        detail::AccumulatePlanarFast(s.planar.data(), s.taken[i].samples.data(),
                                     rex::apu::kAudioFrameSamples);
      }
      ++active_count;
    }

    ++s.periods;
    for (u32 i = 0; i < kMaxStreams; ++i) {
      if (generations[i] != 0 && !have[i]) {
        ++s.starved;
        telemetry::GetCounters().Starved();
      }
    }
    if (now - s.audio_stats_window >= std::chrono::seconds(10)) {
      REXAPU_INFO("[audio] 10 s: {} periods pulled; {} stream periods starved",
                  s.periods - s.periods_logged_at, s.starved - s.starved_logged_at);
      s.periods_logged_at = s.periods;
      s.starved_logged_at = s.starved;
      s.audio_stats_window = now;
    }

    f32* planar_src = (active_count == 1) ? s.taken[first_active].samples.data() : s.planar.data();
    const StereoWeights stereo_w{};

    if (s.dump) {
      const u64 write = s.dump_write.load(std::memory_order_relaxed);
      if (write - s.dump_read.load(std::memory_order_acquire) < s.dump_ring.size()) {
        DumpBlock& block = s.dump_ring[write % s.dump_ring.size()];
        if (active_count == 0) {
          std::memset(block.samples.data(), 0, sizeof(block.samples));
        } else {
          detail::MixStereoFast(block.samples.data(), planar_src, rex::apu::kAudioChannelSamples,
                                stereo_w.center, stereo_w.surround, stereo_w.lfe, stereo_w.scale,
                                1.0f);
        }
        block.starved = 0;
        for (u32 i = 0; i < kMaxStreams; ++i) {
          block.starved += generations[i] != 0 && !have[i];
        }
        s.dump_write.store(write + 1, std::memory_order_release);
      }
    }

    const bool muted = EnvMute() || settings_.mute.Get() ||
                       (settings_.mute_unfocused.Get() && !s.focused.load(std::memory_order_relaxed));
    const f32 master_target = muted ? 0.0f : static_cast<f32>(settings_.gain.Get());
    f32 constant_gain = master_target;
    if (s.master_applied != master_target) {
      if (active_count > 0) {
        detail::RampGainFast(planar_src, rex::apu::kAudioChannelSamples, s.master_applied,
                             master_target);
      }
      constant_gain = 1.0f;
    }
    s.master_applied = master_target;

    const u32 period_samples = out_channels * rex::apu::kAudioChannelSamples;
    f32* dst = direct_dst ? direct_dst : s.out.data();
    if (active_count == 0 || constant_gain == 0.0f) {
      std::memset(dst, 0, size_t{period_samples} * sizeof(f32));
    } else if (out_channels == rex::apu::kAudioFrameChannels) {
      detail::MixSurroundFast(dst, planar_src, rex::apu::kAudioChannelSamples,
                              static_cast<f32>(settings_.center.Get()),
                              static_cast<f32>(settings_.surround.Get()),
                              static_cast<f32>(settings_.lfe.Get()), constant_gain);
    } else {
      detail::MixStereoFast(dst, planar_src, rex::apu::kAudioChannelSamples, stereo_w.center,
                            stereo_w.surround, stereo_w.lfe, stereo_w.scale, constant_gain);
    }

    if (!direct_dst) {
      s.out_channels = out_channels;
      s.out_samples = period_samples;
      s.out_pos = 0;
    }
  };

  auto make_fill = [this] {
    return rex::apu::AudioFill([this](std::span<f32> samples, u32 channels) {
      State& s = *state_;
      std::lock_guard lock(s.mix_mutex);
      s.pad = false;
      const size_t period_samples = size_t{channels} * rex::apu::kAudioChannelSamples;
      size_t done = 0;
      while (done < samples.size()) {
        if (s.out_pos >= s.out_samples || s.out_channels != channels) {
          if (samples.size() - done >= period_samples) {
            // Fast path: mix directly into caller's chunk without staging through s.out.
            s.mix_period(channels, samples.data() + done);
            done += period_samples;
            continue;
          }
          s.mix_period(channels, nullptr);
        }
        const size_t count = std::min<size_t>(samples.size() - done, s.out_samples - s.out_pos);
        std::memcpy(samples.data() + done, s.out.data() + s.out_pos, count * sizeof(f32));
        done += count;
        s.out_pos += static_cast<u32>(count);
      }
      if (EnvMute() || settings_.mute.Get()) {
        std::memset(samples.data(), 0, samples.size() * sizeof(f32));  // belt and braces: the device gets only zeros
      }
    });
  };

  if (s.driver) {
    if (auto opened = s.driver->OpenDevice(rex::apu::kAudioFrameChannels, make_fill())) {
      s.channels = *opened;
      s.device_open = true;
      if (EnvMute() || settings_.mute.Get()) {
        REXAPU_INFO("audio muted");
      }
    } else {
      REXAPU_WARN("the audio device did not open, {}", opened.error().message);
      s.reopen_failed = true;
    }
  }
  s.thread = std::thread([this, make_fill] {
    State& s = *state_;
    auto next = Clock::now() + kPeriod;
    for (;;) {
      const bool pulled = s.driver && s.device_open;
      {
        std::unique_lock lock(s.wake_mutex);
        if (s.wake.wait_until(lock, pulled ? Clock::now() + kDeviceWatch : next,
                              [&] { return s.stop; })) {
          break;
        }
      }
      if (pulled) {
        if (s.driver->IsDeviceLost()) {
          REXAPU_WARN("the audio device was lost");
          s.driver->CloseDevice();
          s.device_open = false;
          s.channels = 2;
          s.reopen_wait = kReopenPeriods;
          next = Clock::now() + kPeriod;
        }
      } else {
        next += kPeriod;
        if (next < Clock::now()) {
          next = Clock::now() + kPeriod;
        }
        {
          std::lock_guard lock(s.mix_mutex);
          s.mix_period(s.channels.load(), nullptr);
        }
        if (s.driver) {
          if (s.reopen_wait > 0) {
            --s.reopen_wait;
          } else if (auto opened =
                         s.driver->OpenDevice(rex::apu::kAudioFrameChannels, make_fill())) {
            s.channels = *opened;
            s.device_open = true;
            if (s.reopen_failed) {
              REXAPU_INFO("the audio device opened");
            }
            if (EnvMute() || settings_.mute.Get()) {
              REXAPU_INFO("audio muted");
            }
            s.reopen_failed = false;
          } else {
            if (!s.reopen_failed) {
              REXAPU_WARN("the audio device did not reopen, {}", opened.error().message);
            } else {
              REXAPU_DEBUG("the audio device still did not reopen, {}", opened.error().message);
            }
            s.reopen_failed = true;
            s.reopen_wait = kReopenPeriods;
          }
        }
      }
    }
    if (s.driver && s.device_open) {
      s.driver->CloseDevice();
      s.device_open = false;
    }
    if (s.dump_thread.joinable()) {
      s.dump_stop = true;
      s.dump_thread.join();
    }
  });
  return Ok();
}

void AudioSystem::Stop() {
  if (!state_->thread.joinable()) {
    return;
  }
  {
    std::lock_guard lock(state_->wake_mutex);
    state_->stop = true;
  }
  state_->wake.notify_all();
  state_->thread.join();
  state_->driver = nullptr;
  state_->channels = 2;
}

}  // namespace rex::apu
