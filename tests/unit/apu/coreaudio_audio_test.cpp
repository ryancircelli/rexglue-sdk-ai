// SPDX-License-Identifier: BSD-3-Clause
#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <span>
#include <thread>
#include <vector>

#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>
#include <rex/platform/process.h>

#include "apu/audio_system.h"
#include "apu/coreaudio/coreaudio_audio_system.h"

#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>

#include "base/driver_context.h"
#include "base/module_group.h"
#include "base/module_registration.h"
#endif

namespace {

using rex::f32;
using rex::f64;
using rex::u32;
using rex::u64;
using rex::apu::coreaudio::CoreAudioSystem;
using rex::apu::coreaudio::SampleRing;

bool EnvMuted() {
  for (const char* name : {"REX_AUDIO_MUTE", "REX_APU_MUTE"}) {
    if (auto v = rex::platform::GetEnvironmentValue(name); v && !v->empty() && *v != "0" &&
                                                           *v != "false") {
      return true;
    }
  }
  return false;
}

bool AnyNonZero(std::span<const f32> samples) {
  return std::ranges::any_of(samples, [](f32 s) { return s != 0.0f; });
}

/** Stands in for the AudioUnit: the test thread calls Render the way the device would. */
class SimDriver final : public rex::apu::IAudioDriver {
 public:
  std::string_view GetName() const override { return "sim"; }
  rex::Result<void> Initialize(rex::IDriverContext&) override { return {}; }
  void Shutdown() override { CloseDevice(); }
  rex::Result<u32> OpenDevice(u32, rex::apu::AudioFill fill) override {
    system.Start(2, std::move(fill), 512, 256);
    ++opens;
    return 2u;
  }
  void CloseDevice() override { system.Stop(); }
  bool IsDeviceLost() const override { return false; }

  CoreAudioSystem system;
  std::atomic<u32> opens{0};
};

struct VirtualRun {
  u64 underruns = 0;
  u32 max_queued = 0;  // deepest the ring got, in frames: the latency it added
  u32 max_target = 0;
  std::vector<f32> left;  // channel 0 of everything rendered
};

/**
 * Runs the feeder and the device on a virtual clock, deterministic under any machine load: the
 * device pulls 256 frames every 5.33 ms and the feeder pumps every half period, except that every
 * `every_ms` one feeder wake-up comes late by the next delay in `late_ms`.
 */
VirtualRun RunVirtual(CoreAudioSystem& system, f64 seconds, std::span<const f64> late_ms,
                      f64 every_ms) {
  constexpr f64 kRenderMs = 256.0 * 1000.0 / rex::apu::kAudioSampleRate;
  constexpr f64 kPumpMs = kRenderMs / 2;
  VirtualRun run;
  std::vector<f32> out(2 * 256);
  f64 next_render = kRenderMs, next_pump = 0, next_late = every_ms;
  size_t late = 0;
  const u64 underruns_before = system.GetStats().underruns;
  while (next_render < seconds * 1000.0) {
    if (next_pump <= next_render) {
      system.Pump();
      const auto stats = system.GetStats();
      run.max_queued = std::max(run.max_queued, stats.queued_frames);
      run.max_target = std::max(run.max_target, stats.target_frames);
      next_pump += kPumpMs;
      if (!late_ms.empty() && next_pump >= next_late) {
        next_pump += late_ms[late++ % late_ms.size()];
        next_late += every_ms;
      }
    } else {
      system.Render(out.data(), 256);
      for (u32 i = 0; i < 256; ++i) {
        run.left.push_back(out[2 * i]);
      }
      next_render += kRenderMs;
    }
  }
  run.underruns = system.GetStats().underruns - underruns_before;
  return run;
}

f32 MaxStep(std::span<const f32> samples) {
  f32 step = 0.0f;
  for (size_t i = 1; i < samples.size(); ++i) {
    step = std::max(step, std::abs(samples[i] - samples[i - 1]));
  }
  return step;
}

void Constant(std::span<f32> samples, u32) {
  std::ranges::fill(samples, 0.5f);
}

}  // namespace

REX_TEST_CASE("coreaudio ring round-trips and wraps", "[apu][coreaudio]") {
  SampleRing ring(10);
  REQUIRE(ring.Capacity() == 16);
  CHECK(ring.WriteAvailable() == 16);
  u32 next = 0;
  u32 expect = 0;
  std::array<f32, 16> in{};
  std::array<f32, 16> out{};
  // Odd sizes walk the indices across the wrap point many times.
  for (int round = 0; round < 50; ++round) {
    for (u32 i = 0; i < 7; ++i) {
      in[i] = static_cast<f32>(next++);
    }
    REQUIRE(ring.Write(in.data(), 7) == 7);
    REQUIRE(ring.Read(out.data(), 7) == 7);
    for (u32 i = 0; i < 7; ++i) {
      REQUIRE(out[i] == static_cast<f32>(expect++));
    }
  }
  // Full: a write past capacity is clipped.
  CHECK(ring.Write(in.data(), 16) == 16);
  CHECK(ring.Write(in.data(), 1) == 0);
  CHECK(ring.ReadAvailable() == 16);
}

REX_TEST_CASE("coreaudio ring fills an underrun with silence", "[apu][coreaudio]") {
  SampleRing ring(8);
  const std::array<f32, 3> in = {1.0f, 2.0f, 3.0f};
  ring.Write(in.data(), 3);
  std::array<f32, 8> out;
  out.fill(9.0f);
  CHECK(ring.Read(out.data(), 8) == 3);
  CHECK(out[0] == 1.0f);
  CHECK(out[2] == 3.0f);
  CHECK(std::all_of(out.begin() + 3, out.end(), [](f32 s) { return s == 0.0f; }));
  CHECK(ring.Read(out.data(), 4) == 0);
  CHECK(!AnyNonZero(std::span<const f32>(out.data(), 4)));
}

REX_TEST_CASE("coreaudio ring survives a producer and consumer thread", "[apu][coreaudio]") {
  SampleRing ring(256);
  constexpr u32 kTotal = 2'000'000;
  std::atomic<bool> ordered{true};
  std::thread producer([&] {
    std::array<f32, 37> chunk;
    u32 sent = 0;
    while (sent < kTotal) {
      const u32 count = std::min<u32>(static_cast<u32>(chunk.size()), kTotal - sent);
      for (u32 i = 0; i < count; ++i) {
        chunk[i] = static_cast<f32>((sent + i) % 1'000'000);
      }
      sent += ring.Write(chunk.data(), count);
    }
  });
  std::thread consumer([&] {
    std::array<f32, 53> chunk;
    u32 got = 0;
    while (got < kTotal) {
      const u32 count = ring.Read(chunk.data(), static_cast<u32>(chunk.size()));
      for (u32 i = 0; i < count; ++i) {
        if (chunk[i] != static_cast<f32>((got + i) % 1'000'000)) {
          ordered = false;
        }
      }
      got += count;
    }
  });
  producer.join();
  consumer.join();
  CHECK(ordered);
  CHECK(ring.ReadAvailable() == 0);
}

REX_TEST_CASE("coreaudio system feeds render and pauses", "[apu][coreaudio]") {
  CoreAudioSystem system;
  std::atomic<u32> fills{0};
  system.Start(
      2,
      [&](std::span<f32> samples, u32 channels) {
        CHECK(channels == 2);
        CHECK(samples.size() == 2 * rex::apu::kAudioChannelSamples);
        std::ranges::fill(samples, 0.25f);
        ++fills;
      },
      512, 256);
  // Start primes the ring before the device starts, so the first render has data.
  CHECK(system.GetStats().queued_frames >= 512);
  std::vector<f32> out(2 * 256);
  for (int i = 0; i < 20; ++i) {
    system.Render(out.data(), 256);
    REQUIRE(std::ranges::all_of(out, [](f32 s) { return s == 0.25f; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(6));
  }
  CHECK(system.GetStats().frames_rendered == 20 * 256);

  system.Pause();
  const u32 queued = system.GetStats().queued_frames;
  system.Render(out.data(), 256);
  CHECK(!AnyNonZero(out));
  CHECK(system.GetStats().queued_frames == queued);
  system.Resume();
  system.Render(out.data(), 256);
  CHECK(AnyNonZero(out));

  system.Stop();
  CHECK(!system.IsRunning());
  const u32 after = fills;
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(fills == after);
}

REX_TEST_CASE("coreaudio system counts underruns", "[apu][coreaudio]") {
  CoreAudioSystem system;
  system.Start(2, [](std::span<f32> samples, u32) { std::ranges::fill(samples, 1.0f); }, 256, 256);
  // Drain far faster than real time: the ring runs dry and pads with silence.
  std::vector<f32> out(2 * 4096);
  system.Render(out.data(), 4096);
  CHECK(system.GetStats().underruns >= 1);
  CHECK(out.back() == 0.0f);
  CHECK(system.GetStats().target_frames == 256);  // no max given: desktop keeps its fixed ring
  system.Stop();
}

REX_TEST_CASE("coreaudio iOS cushion rides out 15-25 ms feeder stalls", "[apu][coreaudio]") {
  // A feeder wake-up 15 to 25 ms late, four times a second for a minute.
  const std::array<f64, 6> late = {15.0, 20.0, 25.0, 18.0, 22.0, 25.0};
  CoreAudioSystem ios;
  ios.Open(2, &Constant, 1536, 256, 2048);
  const VirtualRun run = RunVirtual(ios, 60.0, late, 250.0);
  CHECK(run.underruns == 0);
  CHECK(run.max_target == 1536);  // no underrun, so the cushion never grew
  CHECK(run.max_queued <= 1536);  // 32 ms: latency bounded by the target
  CHECK(std::ranges::all_of(run.left, [](f32 s) { return s == 0.5f; }));

  // The 512-frame desktop ring the phone used before crackles under the same stalls.
  CoreAudioSystem old;
  old.Open(2, &Constant, 512, 256);
  CHECK(RunVirtual(old, 60.0, late, 250.0).underruns > 100);
}

REX_TEST_CASE("coreaudio extreme stall fades, grows the cushion, then shrinks it back",
              "[apu][coreaudio]") {
  CoreAudioSystem system;
  system.Open(2, &Constant, 1536, 256, 2048);
  // Two 60 ms stalls: each empties the ring and grows the cushion one chunk, to the 2048 cap.
  const std::array<f64, 1> stall = {60.0};
  const VirtualRun run = RunVirtual(system, 2.0, stall, 900.0);
  CHECK(run.underruns > 0);
  CHECK(run.max_target == 2048);
  CHECK(run.max_queued <= 2048);
  // Into silence and back out as ramps: no step bigger than one fade increment of the signal.
  CHECK(std::ranges::count(run.left, 0.0f) > 0);
  CHECK(run.left.back() == 0.5f);
  CHECK(MaxStep(run.left) <= 0.5f / CoreAudioSystem::kFadeFrames + 1e-6f);

  // A clean stretch steps the cushion back to where it started, a chunk at a time.
  const VirtualRun calm = RunVirtual(system, 70.0, {}, 0.0);
  CHECK(calm.underruns == 0);
  CHECK(system.GetStats().target_frames == 1536);
  CHECK(MaxStep(calm.left) == 0.0f);
}

REX_TEST_CASE("coreaudio resume and an underrun mid-ramp stay click-free", "[apu][coreaudio]") {
  CoreAudioSystem system;
  system.Open(2, [](std::span<f32> samples, u32) { std::ranges::fill(samples, 1.0f); }, 256, 256);
  std::vector<f32> out(2 * 256);
  std::vector<f32> left;
  auto render = [&](u32 frames) {
    system.Render(out.data(), frames);
    for (u32 i = 0; i < frames; ++i) {
      left.push_back(out[2 * i]);
    }
  };
  render(224);  // 32 frames left in the ring
  system.Pause();
  render(256);  // an interruption cuts at once: the session is already gone
  const size_t resumed_at = left.size() - 1;
  system.Resume();
  render(256);  // ramps up over the 32 frames left, then runs dry half way and decays from there
  CHECK(left[resumed_at + 32] == 0.5f);
  CHECK(left[resumed_at + 64] == 0.0f);
  system.Pump();
  render(256);  // fades back in
  CHECK(left.back() == 1.0f);
  CHECK(system.GetStats().underruns == 1);
  CHECK(MaxStep(std::span<const f32>(left).subspan(resumed_at)) <=
        1.0f / CoreAudioSystem::kFadeFrames + 1e-6f);
}

REX_TEST_CASE("coreaudio system plays through the audio system across restarts",
              "[apu][coreaudio]") {
  if (EnvMuted()) {
    SKIP("REX_AUDIO_MUTE forces silence");
  }
  SimDriver driver;
  // Two runs: the second is the teardown and re-create an iOS app switch does.
  for (int run = 0; run < 2; ++run) {
    rex::apu::AudioSystem audio;
    REQUIRE(audio.Start(&driver).has_value());
    REQUIRE(driver.opens == static_cast<u32>(run + 1));
    CHECK(audio.GetOutputChannels() == 2);
    auto stream = audio.OpenStream({});
    REQUIRE(stream.has_value());
    std::array<f32, rex::apu::kAudioFrameSamples> frame;
    frame.fill(0.5f);

    std::vector<f32> out(2 * 256);
    bool heard = false;
    for (int i = 0; i < 40 && !heard; ++i) {
      (void)audio.Submit(*stream, frame);
      driver.system.Render(out.data(), 256);
      heard = AnyNonZero(out);
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    CHECK(heard);

    // Mute: once the ring drains past the gain ramp, the device gets only zeros.
    REQUIRE(audio.GetSettings().mute.SetText(rex::SettingLayer::kTitle, "true").has_value());
    bool silent = false;
    for (int i = 0; i < 80 && !silent; ++i) {
      (void)audio.Submit(*stream, frame);
      driver.system.Render(out.data(), 256);
      silent = !AnyNonZero(out);
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    CHECK(silent);

    audio.CloseStream(*stream);
    audio.Stop();
    CHECK(!driver.system.IsRunning());
  }
}

#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
REX_TEST_CASE("coreaudio driver opens the default output", "[apu][coreaudio]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexapu-coreaudio").has_value());
  REQUIRE(group.Connect().has_value());
  std::unique_ptr<rex::apu::IAudioDriver> driver;
  for (const rex::DriverRegistration* registration :
       rex::test::GetRegistrations(group, rex::DriverType::kAudio)) {
    if (registration->name == "coreaudio") {
      driver.reset(static_cast<rex::apu::IAudioDriver*>(registration->create().release()));
    }
  }
  REQUIRE(driver);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  std::atomic<int> pulls{0};
  std::atomic<bool> aligned{true};
  auto channels = driver->OpenDevice(6, [&](std::span<f32> samples, u32 count) {
    if (samples.empty() || samples.size() % count != 0) {
      aligned = false;
    }
    std::ranges::fill(samples, 0.0f);
    ++pulls;
  });
  if (!channels) {
    driver->Shutdown();
    SKIP("no output device: " << channels.error().message);
  }
  CHECK((*channels == 2 || *channels == 6));
  // Priming fills the ring before the unit starts; more pulls mean the render thread drains it.
  const int primed = pulls;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (pulls < primed + 10 && std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(pulls >= primed + 10);
  CHECK(aligned);
  CHECK(!driver->IsDeviceLost());
  driver->CloseDevice();
  const int closed = pulls;
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK(pulls == closed);
  // Reopen after close, as the audio system does after a lost device.
  REQUIRE(driver->OpenDevice(2, [](std::span<f32> samples, u32) {
                  std::ranges::fill(samples, 0.0f);
                }).has_value());
  driver->CloseDevice();
  driver->Shutdown();
}
#endif

REX_TEST_CASE("apu.driver auto resolves per platform", "[apu][coreaudio]") {
  if (rex::platform::GetEnvironmentValue("REX_APU_DRIVER")) {
    SKIP("REX_APU_DRIVER is set");
  }
  CHECK(rex::apu::ResolveAudioDriver("auto") == (REX_PLATFORM_MAC ? "coreaudio" : "sdl3"));
  CHECK(rex::apu::ResolveAudioDriver("") == rex::apu::ResolveAudioDriver("auto"));
  CHECK(rex::apu::ResolveAudioDriver("sdl") == "sdl3");
  CHECK(rex::apu::ResolveAudioDriver("coreaudio") == "coreaudio");
  CHECK(rex::apu::ResolveAudioDriver("none") == "none");
  rex::platform::SetEnvironmentValue("REX_APU_DRIVER", "sdl");
  CHECK(rex::apu::ResolveAudioDriver("auto") == "sdl3");
  CHECK(rex::apu::ResolveAudioDriver("none") == "none");
  rex::platform::UnsetEnvironmentValue("REX_APU_DRIVER");
}
