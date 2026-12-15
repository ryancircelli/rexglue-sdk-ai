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
using rex::u32;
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
  system.Stop();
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
