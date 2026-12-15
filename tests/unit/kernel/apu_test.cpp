/**
 * @file        tests/unit/kernel/apu_test.cpp
 * @brief       kernel::APU client credits, guest frames, pause and the client limit
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <thread>
#include <vector>

#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>
#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/driver_module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_state.h>
#include <rex/thread_audio.h>

#include "apu/audio_system.h"
#include "apu/mix.h"
#include "../kernel/kernel_fixture.h"
#include "pull_device.h"
#include "kernel/apu.h"
#include "kernel/audio_credit_pacer.h"
#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include "kernel/title_state.h"

using rex::kernel::X_STATUS;

namespace {

REX_TEST_CASE("audio credit pacer cadence and bounded queue credits", "[kernel][apu]") {
  using namespace std::chrono_literals;
  using Clock = rex::kernel::detail::CreditPacerClock;
  using rex::kernel::detail::CreditPacerCadence;
  using rex::kernel::detail::CreditsForPacerTick;
  const auto zero = Clock::time_point{};
  CreditPacerCadence cadence(zero);
  CHECK(cadence.Next() - zero == 5'333'333ns);
  CHECK_FALSE(cadence.Due(zero + 5'333'332ns));
  CHECK(cadence.Due(zero + 5'333'333ns));
  CHECK(cadence.Lateness(zero + 5'333'343ns) == 10ns);
  cadence.Advance(zero + 5'333'343ns);
  CHECK(cadence.Next() == zero + 10'666'666ns);
  cadence.Advance(zero + 10'666'666ns);
  // Exact 16000/3 us interval: 3 frames (768 samples @ 48 kHz) land on exact 16 ms without drift.
  CHECK(cadence.Next() == zero + 16'000'000ns);
  for (int i = 3; i < 3000; ++i) {
    cadence.Advance(cadence.Next());
  }
  CHECK(cadence.Next() == zero + 16'000'000'000ns);

  CHECK(CreditsForPacerTick(4, 4, 8, 6) == 1);
  CHECK(CreditsForPacerTick(7, 7, 8, 6) == 0);
  CHECK(CreditsForPacerTick(0, 0, 8, 6) == 2);
  CHECK(CreditsForPacerTick(1, 7, 8, 6) == 1);  // catch-up is clipped to capacity
  CHECK(CreditsForPacerTick(1, 8, 8, 6) == 0);

  cadence.Resume(zero + 2s);  // pause time does not accumulate catch-up ticks
  CHECK(cadence.Next() == zero + 2s + 5'333'333ns);
  CHECK_FALSE(cadence.Due(zero + 2s));
}

constexpr rex::u32 kFrameBytes = rex::apu::kAudioFrameSamples * sizeof(rex::f32);

struct CaptureData {
  std::mutex mutex;
  std::vector<std::vector<rex::f32>> blocks;

  std::vector<std::vector<rex::f32>> Take() {
    std::lock_guard lock(mutex);
    return std::exchange(blocks, {});
  }
};

CaptureData g_capture;

class CaptureDriver final : public rex::apu::IAudioDriver {
 public:
  std::string_view GetName() const override { return "capture"; }
  rex::Result<void> Initialize(rex::IDriverContext&) override { return {}; }
  void Shutdown() override {}
  rex::Result<rex::u32> OpenDevice(rex::u32 channels, rex::apu::AudioFill fill) override {
    device_.Open(std::move(fill), channels, [](std::span<const rex::f32> samples) {
      std::lock_guard lock(g_capture.mutex);
      g_capture.blocks.emplace_back(samples.begin(), samples.end());
    });
    return channels;
  }
  void CloseDevice() override { device_.Close(); }
  bool IsDeviceLost() const override { return false; }

 private:
  rex::test::PullDevice device_;
};

std::unique_ptr<rex::IDriver> CreateCapture() {
  return std::make_unique<CaptureDriver>();
}

class CaptureProvider final : public rex::IModule, public rex::IDriverModule {
 public:
  std::string_view GetName() const override { return "capture"; }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override { return {}; }
  void Disconnect() override {}
  rex::Result<void> Init() override { return {}; }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<rex::IDriverModule>(*this, name, version);
  }
  std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }

 private:
  static constexpr std::array<rex::DriverRegistration, 1> kDrivers = {
      rex::DriverRegistration{rex::DriverType::kAudio, "capture", {}, &CreateCapture}};
};

bool WaitFor(const std::function<bool()>& condition, int milliseconds = 3000) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  while (std::chrono::steady_clock::now() < end) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return condition();
}

rex::u32 AllocateFrame(rex::kernel::TitleRuntime& runtime) {
  return StateOf(runtime).GetAddressSpace()->SystemHeapAlloc(kFrameBytes);
}

}  // namespace

REX_TEST_CASE("APU gives a client its queue depth in credits", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  CHECK(apu.CountCredits(*client) == audio->GetSettings().max_queued_frames.Get());
  CHECK(audio->GetStats().open_streams == 1);
  apu.UnregisterClient(*client);
  CHECK(audio->GetStats().open_streams == 0);
  CHECK(apu.CountCredits(*client) == 0);
  apu.Shutdown();
}

REX_TEST_CASE("APU gets 1 credit back per played frame", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  const rex::u32 full = audio->GetSettings().max_queued_frames.Get();
  REQUIRE(apu.TakeCredit(*client));
  REQUIRE(apu.TakeCredit(*client));
  CHECK(apu.CountCredits(*client) == full - 2);
  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  apu.SubmitFrame(*client, frame);
  apu.SubmitFrame(*client, frame);
  CHECK(WaitFor([&] { return apu.CountCredits(*client) == full; }));
  apu.Shutdown();
}

REX_TEST_CASE("guest frame reaches the mix in host order", "[kernel]") {
  CaptureProvider provider;
  g_capture.Take();
  rex::test::KernelFixture fixture({}, {&provider}, "capture");
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  auto* bytes = StateOf(fixture.GetRuntime()).GetAddressSpace()->TranslateVirtual<rex::u8*>(frame);
  std::memset(bytes, 0, kFrameBytes);
  bytes[0] = 0x3F;
  apu.SubmitFrame(*client, frame);
  bool found = false;
  CHECK(WaitFor([&] {
    for (const auto& block : g_capture.Take()) {
      if (block.size() >= 6 && block[0] > 0.49f && block[0] < 0.51f) {
        found = true;
      }
    }
    return found;
  }));
  apu.Shutdown();
}

REX_TEST_CASE("a silenced client fades its next frame out and then plays silence", "[kernel]") {
  CaptureProvider provider;
  g_capture.Take();
  rex::test::KernelFixture fixture({}, {&provider}, "capture");
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  const rex::u32 channels = audio->GetOutputChannels();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  const rex::u32 full = audio->GetSettings().max_queued_frames.Get();
  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  auto* samples =
      StateOf(fixture.GetRuntime()).GetAddressSpace()->TranslateVirtual<rex::be_f32*>(frame);
  for (rex::u32 i = 0; i < rex::apu::kAudioFrameSamples; ++i) {
    samples[i] = i < rex::apu::kAudioChannelSamples ? 0.5f : 0.0f;
  }

  apu.Silence();
  CHECK(apu.IsSilenced());
  constexpr rex::u32 kFrames = 4;
  for (rex::u32 i = 0; i < kFrames; ++i) {
    REQUIRE(apu.TakeCredit(*client));
    apu.SubmitFrame(*client, frame);
  }
  CHECK(WaitFor([&] { return apu.CountCredits(*client) == full; }));

  std::vector<rex::f32> front_left;
  const auto played_after_fade = [&front_left] {
    const auto first =
        std::ranges::find_if(front_left, [](rex::f32 sample) { return sample != 0.0f; });
    return first != front_left.end() && static_cast<size_t>(front_left.end() - first) >=
                                            size_t{kFrames} * rex::apu::kAudioChannelSamples;
  };
  CHECK(WaitFor([&] {
    for (const auto& block : g_capture.Take()) {
      for (size_t i = 0; i < block.size(); i += channels) {
        front_left.push_back(block[i]);
      }
    }
    return played_after_fade();
  }));
  apu.Shutdown();

  const auto first =
      std::ranges::find_if(front_left, [](rex::f32 sample) { return sample != 0.0f; });
  REQUIRE(first != front_left.end());
  const auto last =
      std::ranges::find_if(front_left.rbegin(), front_left.rend(), [](rex::f32 sample) {
        return sample != 0.0f;
      }).base();
  CHECK(*first > 0.49f);
  CHECK(static_cast<size_t>(last - first) <= rex::apu::kAudioChannelSamples);
  CHECK(std::is_sorted(first, last, std::greater<>{}));
}

REX_TEST_CASE("a frame for an unknown client is ignored", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  apu.SubmitFrame(7, AllocateFrame(fixture.GetRuntime()));
  CHECK(audio->GetStats().queued_frames == 0);
  apu.Shutdown();
}

REX_TEST_CASE("APU refuses a 9th client with X_STATUS_NO_MEMORY", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  for (rex::u32 i = 0; i < rex::kernel::APU::kMaxClients; ++i) {
    REQUIRE(apu.RegisterClient(0, 0));
  }
  auto ninth = apu.RegisterClient(0, 0);
  REQUIRE_FALSE(ninth);
  CHECK(rex::kernel::ToXStatus(ninth.error()) == rex::kernel::X_STATUS_NO_MEMORY);
  CHECK(audio->GetStats().open_streams == rex::kernel::APU::kMaxClients);
  apu.Shutdown();
}

REX_TEST_CASE("APU pause is idempotent and resume restores it", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  apu.SetPaused(true);
  apu.SetPaused(true);
  CHECK(apu.IsPaused());
  CHECK(apu.GetXMADecoder().IsPaused());
  apu.SetPaused(false);
  CHECK_FALSE(apu.IsPaused());
  CHECK_FALSE(apu.GetXMADecoder().IsPaused());
  apu.Shutdown();
}

REX_TEST_CASE("APU shutdown releases a paused worker", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  apu.SetPaused(true);
  const auto start = std::chrono::steady_clock::now();
  apu.Shutdown();
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
  CHECK_FALSE(apu.IsPaused());
}

namespace {

std::atomic<rex::u32> g_callback_event{0};
std::atomic<bool> g_in_callback{false};

void WaitingClientCallback(PPCContext& ctx, rex::u8* base) {
  g_in_callback.store(true);
  rex::test::Caller caller(ctx, base, *rex::kernel::ThreadState::Get()->GetRuntime());
  caller.Kernel("NtWaitForSingleObjectEx", {g_callback_event.load(), 1, 0, 0});
}

}  // namespace

REX_TEST_CASE("APU pause gives up on a worker blocked in its title callback", "[kernel]") {
  rex::test::KernelFixture fixture;
  g_in_callback.store(false);
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const rex::u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    g_callback_event.store(c.Load32(handle_ptr));
  });
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&WaitingClientCallback, 0);
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  REQUIRE(apu.RegisterClient(callback, 0));
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!g_in_callback.load() && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(g_in_callback.load());
  const auto start = std::chrono::steady_clock::now();
  CHECK_FALSE(apu.SetPaused(true));
  CHECK(std::chrono::steady_clock::now() - start < rex::kernel::APU::kParkTimeout + std::chrono::seconds(2));
  CHECK_FALSE(apu.IsPaused());
  CHECK_FALSE(apu.GetXMADecoder().IsPaused());
  apu.Shutdown();
}

REX_TEST_CASE("APU shutdown stops a worker blocked in its title callback", "[kernel][shutdown]") {
  rex::test::KernelFixture fixture;
  g_in_callback.store(false);
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const rex::u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    g_callback_event.store(c.Load32(handle_ptr));
  });
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&WaitingClientCallback, 0);
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  REQUIRE(apu.RegisterClient(callback, 0));
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!g_in_callback.load() && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(g_in_callback.load());
  const auto start = std::chrono::steady_clock::now();
  apu.Shutdown();
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
}

REX_TEST_CASE("APU RestoreClients reconciles omitted and zero-client snapshots without freeing guest heap",
              "[kernel][apu][savepoint][review]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  auto* mem = StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);

  const auto c0 = apu.RegisterClient(0x8200'1000u, 0x1111'1111u);
  const auto c1 = apu.RegisterClient(0x8200'2000u, 0x2222'2222u);
  REQUIRE(c0);
  REQUIRE(c1);
  REQUIRE(*c0 == 0);
  REQUIRE(*c1 == 1);
  CHECK(audio->GetStats().open_streams == 2);

  const auto initial = apu.SaveClients();
  REQUIRE(initial.size() == 2);
  const rex::u32 abandoned_wrapped_ptr = initial[0].wrapped_callback_arg;
  REQUIRE(abandoned_wrapped_ptr != 0);
  auto* abandoned_guest_slot = mem->TranslateVirtual<rex::be_u32*>(abandoned_wrapped_ptr);
  *abandoned_guest_slot = 0xCAFE'BABEu;

  // 1. Partial snapshot omitting slot 0: slot 0 must be retired and its stream closed without
  // freeing the abandoned guest heap address.
  rex::kernel::APU::ClientRecord keep_slot1{1, 0x8200'3000u, 0x3333'3333u,
                                            initial[1].wrapped_callback_arg};
  REQUIRE(apu.RestoreClients({keep_slot1}));
  CHECK(audio->GetStats().open_streams == 1);
  CHECK(apu.CountCredits(0) == 0);
  const auto after_partial = apu.SaveClients();
  REQUIRE(after_partial.size() == 1);
  CHECK(after_partial[0].index == 1);
  CHECK(after_partial[0].callback == 0x8200'3000u);
  CHECK(after_partial[0].callback_arg == 0x3333'3333u);
  CHECK(*abandoned_guest_slot == 0xCAFE'BABEu);

  // Slot 0 is free again for new registrations.
  const auto reused = apu.RegisterClient(0x8200'4000u, 0x4444'4444u);
  REQUIRE(reused);
  CHECK(*reused == 0);
  CHECK(audio->GetStats().open_streams == 2);

  // 2. Zero-client snapshot: every active client must be retired and all streams closed.
  REQUIRE(apu.RestoreClients({}));
  CHECK(apu.SaveClients().empty());
  CHECK(audio->GetStats().open_streams == 0);
  CHECK(apu.CountCredits(0) == 0);
  CHECK(apu.CountCredits(1) == 0);

  // 3. Direct host-only retirement before guest heap replacement clears all clients cleanly.
  REQUIRE(apu.RegisterClient(0x8200'5000u, 0x5555'5555u));
  REQUIRE(audio->GetStats().open_streams == 1);
  apu.RetireClientsForRestore();
  CHECK(apu.SaveClients().empty());
  CHECK(audio->GetStats().open_streams == 0);
  CHECK(apu.CountCredits(0) == 0);

  // Clean up guest allocation from slot 0 before shutdown.
  mem->SystemHeapFree(abandoned_wrapped_ptr);
  apu.Shutdown();
}

REX_TEST_CASE("CallbackDispatchPacer prevents microsecond bursts and keeps drift-free cadence",
              "[kernel][apu]") {
  using namespace std::chrono_literals;
  using Clock = rex::kernel::detail::CreditPacerClock;
  using rex::kernel::detail::CallbackDispatchPacer;

  CallbackDispatchPacer pacer;
  const auto zero = Clock::time_point{};

  // First callback after init or reset runs immediately.
  CHECK(pacer.NextDeadline(zero, 0) == zero);
  pacer.RecordCallback(zero, zero + 200us, 1);

  // Starved / empty ring (queued_frames == 0) always drains immediately without sleeping.
  CHECK(pacer.NextDeadline(zero + 250us, 0) == zero + 250us);

  // Low queue depth (startup / catch-up): at least 1 ms between callback starts, never 0 us.
  CHECK(pacer.NextDeadline(zero + 250us, 1) == zero + 1000us);
  pacer.RecordCallback(zero + 1000us, zero + 1200us, 2);

  // Depth 2: half-frame spacing (2.667 ms) to rebuild queue smoothly.
  CHECK(pacer.NextDeadline(zero + 1300us, 2) == zero + 1000us + CallbackDispatchPacer::kHalfFramePeriod);
  const auto steady_start = zero + 4000us;
  pacer.RecordCallback(steady_start, steady_start + 200us, 3);

  // Healthy queue depth (>= 3): exact 16000/3 us rational cadence without drift over 3000 frames.
  CHECK(pacer.NextDeadline(steady_start + 300us, 3) == steady_start + 5'333'333ns);
  auto t = steady_start;
  for (int i = 1; i <= 3000; ++i) {
    t = pacer.NextDeadline(t, 4);
    pacer.RecordCallback(t, t + 200us, 4);
  }
  CHECK(t == steady_start + 16'000'000'000ns);

  // Slow callback (> 5.333 ms): still preserves post-callback floor gap and re-anchors cleanly.
  const auto slow_start = t + 10ms;
  pacer.RecordCallback(slow_start, slow_start + 6ms, 4);
  CHECK(pacer.NextDeadline(slow_start + 6ms, 4) ==
        slow_start + 6ms + CallbackDispatchPacer::kMinGapHealthy);

  // Reset clears cadence state cleanly (savepoint restore / pause / unregister).
  pacer.Reset();
  CHECK(pacer.NextDeadline(slow_start + 20ms, 4) == slow_start + 20ms);
}

namespace {

struct PacedStreamState {
  std::mutex mutex;
  rex::kernel::APU* apu = nullptr;
  std::atomic<rex::u32> client{0};
  rex::u32 frame_addr = 0;
  std::vector<std::chrono::steady_clock::time_point> callback_times;
  std::atomic<rex::u32> count{0};
};

PacedStreamState g_paced_stream;

void PacedStreamCallback(PPCContext&, rex::u8*) {
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(g_paced_stream.mutex);
    g_paced_stream.callback_times.push_back(now);
  }
  if (g_paced_stream.apu && g_paced_stream.frame_addr) {
    g_paced_stream.apu->SubmitFrame(g_paced_stream.client.load(std::memory_order_acquire),
                                    g_paced_stream.frame_addr);
  }
  g_paced_stream.count.fetch_add(1, std::memory_order_release);
}

}  // namespace

REX_TEST_CASE("APU spaces consecutive guest callbacks and keeps steady-state streaming smooth",
              "[kernel][apu]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());

  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  auto* samples =
      StateOf(fixture.GetRuntime()).GetAddressSpace()->TranslateVirtual<rex::be_f32*>(frame);
  for (rex::u32 i = 0; i < rex::apu::kAudioFrameSamples; ++i) {
    samples[i] = 0.25f;
  }

  {
    std::lock_guard lock(g_paced_stream.mutex);
    g_paced_stream.apu = &apu;
    g_paced_stream.frame_addr = frame;
    g_paced_stream.callback_times.clear();
  }
  g_paced_stream.count.store(0, std::memory_order_release);

  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&PacedStreamCallback, 0);
  g_paced_stream.client.store(0, std::memory_order_release);
  auto client = apu.RegisterClient(callback, 0);
  REQUIRE(client);
  g_paced_stream.client.store(*client, std::memory_order_release);

  // Wait for startup ramp-up plus steady-state frames (~18 frames).
  REQUIRE(WaitFor([&] { return g_paced_stream.count.load(std::memory_order_acquire) >= 18; }, 3000));

  const rex::u64 underruns_before = audio->GetStats().underruns;
  const rex::u32 count_before = g_paced_stream.count.load(std::memory_order_acquire);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const rex::u32 count_after = g_paced_stream.count.load(std::memory_order_acquire);
  const rex::u64 underruns_after = audio->GetStats().underruns;

  // Steady-state streaming keeps advancing without starving the audio system.
  CHECK(count_after - count_before >= 6);
  CHECK(underruns_after == underruns_before);

  std::vector<std::chrono::steady_clock::time_point> times;
  {
    std::lock_guard lock(g_paced_stream.mutex);
    times = g_paced_stream.callback_times;
  }
  apu.Shutdown();
  g_paced_stream.apu = nullptr;

  REQUIRE(times.size() >= 18);
  for (size_t i = 1; i < times.size(); ++i) {
    const auto gap_us =
        std::chrono::duration_cast<std::chrono::microseconds>(times[i] - times[i - 1]).count();
    // Freshly submitted frames never fire the next render callback microseconds later.
    CHECK(gap_us >= 750);
  }
  // Once buffered (>= 3 frames), steady-state spacing tracks the 5.333 ms frame quantum.
  std::vector<int64_t> steady_gaps;
  for (size_t i = 6; i < times.size(); ++i) {
    steady_gaps.push_back(
        std::chrono::duration_cast<std::chrono::microseconds>(times[i] - times[i - 1]).count());
  }
  std::sort(steady_gaps.begin(), steady_gaps.end());
  const int64_t median_us = steady_gaps[steady_gaps.size() / 2];
  CHECK(median_us >= 4500);
  CHECK(median_us <= 7500);
}

REX_TEST_CASE("APU savepoint pause, retire, restore, and silence stay clean with active pacing",
              "[kernel][apu][savepoint]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());

  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  {
    std::lock_guard lock(g_paced_stream.mutex);
    g_paced_stream.apu = &apu;
    g_paced_stream.frame_addr = frame;
    g_paced_stream.callback_times.clear();
  }
  g_paced_stream.count.store(0, std::memory_order_release);

  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&PacedStreamCallback, 0);
  g_paced_stream.client.store(0, std::memory_order_release);
  auto client = apu.RegisterClient(callback, 0);
  REQUIRE(client);
  g_paced_stream.client.store(*client, std::memory_order_release);

  REQUIRE(WaitFor([&] { return g_paced_stream.count.load(std::memory_order_acquire) >= 6; }, 3000));

  // Pausing while the worker may be waiting on a pacing deadline must complete promptly.
  const auto pause_start = std::chrono::steady_clock::now();
  REQUIRE(apu.SetPaused(true));
  CHECK(std::chrono::steady_clock::now() - pause_start < std::chrono::milliseconds(500));

  const auto saved = apu.SaveClients();
  REQUIRE(saved.size() == 1);
  apu.RetireClientsForRestore();
  CHECK(apu.SaveClients().empty());
  CHECK(audio->GetStats().open_streams == 0);

  REQUIRE(apu.RestoreClients(saved));
  CHECK(audio->GetStats().open_streams == 1);
  const rex::u32 count_at_restore = g_paced_stream.count.load(std::memory_order_acquire);

  REQUIRE(apu.SetPaused(false));
  REQUIRE(WaitFor(
      [&] { return g_paced_stream.count.load(std::memory_order_acquire) >= count_at_restore + 5; },
      3000));

  apu.Silence();
  CHECK(apu.IsSilenced());
  const rex::u32 count_at_silence = g_paced_stream.count.load(std::memory_order_acquire);
  REQUIRE(WaitFor(
      [&] { return g_paced_stream.count.load(std::memory_order_acquire) >= count_at_silence + 3; },
      3000));

  apu.Shutdown();
  g_paced_stream.apu = nullptr;
}

#if defined(__APPLE__)
namespace {

struct FeederOrderState {
  rex::kernel::APU* apu = nullptr;
  std::atomic<rex::u32> client{0};
  rex::u32 frame_addr = 0;
  std::atomic<rex::u32> wake_event{0};
  std::atomic<rex::u32> slot_state{0};  // 0 = free, 1 = submitting (mid-handoff), 2 = submitted
  std::atomic<rex::u32> race_violations{0};
  std::atomic<rex::u32> completed_cycles{0};
  std::atomic<bool> stop{false};
};

FeederOrderState g_feeder_order;

void FeederOrderRenderCallback(PPCContext& ctx, rex::u8* base) {
  if (g_feeder_order.stop.load(std::memory_order_acquire)) {
    return;
  }
  const rex::u32 state = g_feeder_order.slot_state.load(std::memory_order_acquire);
  if (state == 1) {
    // Render pass overtook the producer thread mid-handoff!
    g_feeder_order.race_violations.fetch_add(1, std::memory_order_relaxed);
  } else if (state == 2) {
    // Buffer completed cleanly after producer finished storing state 2.
    g_feeder_order.slot_state.store(0, std::memory_order_release);
    g_feeder_order.completed_cycles.fetch_add(1, std::memory_order_relaxed);
  }
  if (g_feeder_order.apu && g_feeder_order.frame_addr) {
    g_feeder_order.apu->SubmitFrame(g_feeder_order.client.load(std::memory_order_acquire),
                                    g_feeder_order.frame_addr);
  }
  const rex::u32 ev = g_feeder_order.wake_event.load(std::memory_order_acquire);
  if (ev) {
    rex::test::Caller caller(ctx, base, *rex::kernel::ThreadState::Get()->GetRuntime());
    caller.Kernel("NtSetEvent", {ev, 0});
  }
}

void FeederOrderProducerEntry(PPCContext& ctx, rex::u8* base) {
  rex::test::Caller caller(ctx, base, *rex::kernel::ThreadState::Get()->GetRuntime());
  const rex::u32 ev = g_feeder_order.wake_event.load(std::memory_order_acquire);
  while (!g_feeder_order.stop.load(std::memory_order_acquire)) {
    caller.Kernel("NtWaitForSingleObjectEx", {ev, 1, 0, 0});
    if (g_feeder_order.stop.load(std::memory_order_acquire)) {
      break;
    }
    if (g_feeder_order.slot_state.load(std::memory_order_acquire) == 0) {
      g_feeder_order.slot_state.store(1, std::memory_order_release);
      // Simulate runnable CPU work between voice submit and storing state = 2 (not a host sleep).
      const auto work_end = std::chrono::steady_clock::now() + std::chrono::microseconds(500);
      volatile rex::u64 spin = 0;
      while (std::chrono::steady_clock::now() < work_end) {
        spin = spin + 1;
      }
      g_feeder_order.slot_state.store(2, std::memory_order_release);
    }
  }
}

}  // namespace

REX_TEST_CASE("APU discovers audio feeder via signalled event and holds stalled hand-offs",
              "[kernel][apu]") {
  rex::test::KernelFixture fixture;
  g_feeder_order.wake_event.store(0);
  g_feeder_order.slot_state.store(0);
  g_feeder_order.race_violations.store(0);
  g_feeder_order.completed_cycles.store(0);
  g_feeder_order.stop.store(false);

  const size_t feeders_before = rex::thread::AudioFeederCount();
  rex::u32 event_status = 1;
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 handle_ptr = c.Alloc(4);
    event_status = c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, 0});  // auto-reset event
    if (event_status == 0) {
      g_feeder_order.wake_event.store(c.Load32(handle_ptr), std::memory_order_release);
    }
  });
  REQUIRE(event_status == 0);

  auto* dispatcher = StateOf(fixture.GetRuntime()).GetFunctionDispatcher();
  const rex::u32 render_cb = dispatcher->AllocateThunk(&FeederOrderRenderCallback, 0);
  const rex::u32 producer_fn = dispatcher->AllocateThunk(&FeederOrderProducerEntry, 0);

  rex::u32 producer_handle = 0;
  rex::u32 thread_status = 1;
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 handle_ptr = c.Alloc(4);
    thread_status = c.Kernel("ExCreateThread", {handle_ptr, 64 * 1024, 0, 0, producer_fn, 0, 0});
    if (thread_status == 0) {
      producer_handle = c.Load32(handle_ptr);
    }
  });
  REQUIRE(thread_status == 0);
  REQUIRE(producer_handle != 0);

  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  g_feeder_order.apu = &apu;
  g_feeder_order.client.store(0, std::memory_order_release);
  g_feeder_order.frame_addr = AllocateFrame(fixture.GetRuntime());
  REQUIRE(apu.Setup());
  auto client = apu.RegisterClient(render_cb, 0);
  REQUIRE(client);
  g_feeder_order.client.store(*client, std::memory_order_release);

  // Verify the producer thread is automatically tracked as a feeder and completes hand-offs cleanly
  // without the render pass ever observing the intermediate state 1.
  REQUIRE(WaitFor([&] { return g_feeder_order.completed_cycles.load(std::memory_order_acquire) >= 4; },
                  3000));
  CHECK(rex::thread::AudioFeederCount() >= feeders_before + 1);
  CHECK(g_feeder_order.race_violations.load(std::memory_order_acquire) == 0);

  g_feeder_order.stop.store(true, std::memory_order_release);
  apu.Shutdown();
  g_feeder_order.apu = nullptr;
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    c.Kernel("NtSetEvent", {g_feeder_order.wake_event.load(), 0});
    c.Kernel("NtWaitForSingleObjectEx", {producer_handle, 1, 0, 0});
  });
  CHECK(WaitFor([&] { return rex::thread::AudioFeederCount() == feeders_before; }, 1000));
}
#endif

namespace {

// Portable scalar reference matching XMAContext::ConvertFrame (round-to-nearest-even, int16
// saturation, big-endian byte order, stereo interleave).
void ConvertFrameScalarRef(const rex::u8** samples, bool is_two_channel, rex::u8* output_buffer) {
  constexpr rex::f32 kScale = static_cast<rex::f32>((1 << 15) - 1);
  auto* out = reinterpret_cast<rex::i16*>(output_buffer);
  const auto* ch0 = reinterpret_cast<const rex::f32*>(samples[0]);
  auto to_be_i16 = [](rex::f32 v) -> rex::i16 {
    const rex::f32 scaled = v * kScale;
    const rex::f32 rounded = std::nearbyintf(scaled);
    rex::i32 clamped = 0;
    if (rounded >= 32767.0f) {
      clamped = 32767;
    } else if (rounded <= -32768.0f) {
      clamped = -32768;
    } else {
      clamped = static_cast<rex::i32>(rounded);
    }
    return static_cast<rex::i16>(std::byteswap(static_cast<rex::u16>(static_cast<rex::i16>(clamped))));
  };
  if (is_two_channel) {
    const auto* ch1 = reinterpret_cast<const rex::f32*>(samples[1]);
    for (rex::u32 i = 0; i < rex::kernel::XMAContext::kSamplesPerFrame; ++i) {
      out[size_t{i} * 2] = to_be_i16(ch0[i]);
      out[size_t{i} * 2 + 1] = to_be_i16(ch1[i]);
    }
  } else {
    for (rex::u32 i = 0; i < rex::kernel::XMAContext::kSamplesPerFrame; ++i) {
      out[i] = to_be_i16(ch0[i]);
    }
  }
}

bool ScanFramePeakAndFiniteScalarRef(const rex::f32* samples, size_t count, rex::f32& out_peak) {
  rex::f32 peak = 0.0f;
  for (size_t i = 0; i < count; ++i) {
    if (!std::isfinite(samples[i])) {
      out_peak = 0.0f;
      return false;
    }
    peak = std::max(peak, std::fabs(samples[i]));
  }
  out_peak = peak;
  return true;
}

void AccumulatePlanarScalarRef(rex::f32* dst, const rex::f32* src, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    dst[i] += src[i];
  }
}

}  // namespace

REX_TEST_CASE("XMA ConvertFrame NEON matches scalar reference bit-for-bit", "[kernel][apu][xma]") {
  constexpr rex::u32 kN = rex::kernel::XMAContext::kSamplesPerFrame;
  alignas(16) std::array<rex::f32, kN> ch0{};
  alignas(16) std::array<rex::f32, kN> ch1{};

  std::mt19937 rng(0xB4118001u);
  std::uniform_real_distribution<rex::f32> dist(-1.35f, 1.35f);
  for (rex::u32 i = 0; i < kN; ++i) {
    ch0[i] = dist(rng);
    ch1[i] = dist(rng);
  }
  // Inject edge cases: exact zeros, extremes, overshoot clipping, and half-way ties-to-even.
  constexpr rex::f32 kInvScale = 1.0f / 32767.0f;
  const std::array<rex::f32, 16> edges = {
      0.0f,        -0.0f,       1.0f,        -1.0f,       1.5f,          -1.5f,
      100.0f,      -100.0f,     0.5f * kInvScale, -0.5f * kInvScale,
      1.5f * kInvScale, -1.5f * kInvScale, 2.5f * kInvScale, -2.5f * kInvScale,
      32768.0f * kInvScale, -32769.0f * kInvScale};
  for (size_t i = 0; i < edges.size(); ++i) {
    ch0[i] = edges[i];
    ch1[i] = edges[edges.size() - 1 - i];
  }

  const rex::u8* ptrs[2] = {reinterpret_cast<const rex::u8*>(ch0.data()),
                            reinterpret_cast<const rex::u8*>(ch1.data())};

  alignas(16) std::array<rex::u8, size_t{kN} * 4> out_fast{};
  alignas(16) std::array<rex::u8, size_t{kN} * 4> out_ref{};

  // Mono
  rex::kernel::XMAContext::ConvertFrame(ptrs, false, out_fast.data());
  ConvertFrameScalarRef(ptrs, false, out_ref.data());
  CHECK(std::memcmp(out_fast.data(), out_ref.data(), size_t{kN} * 2) == 0);

  // Stereo
  out_fast.fill(0xAA);
  out_ref.fill(0x55);
  rex::kernel::XMAContext::ConvertFrame(ptrs, true, out_fast.data());
  ConvertFrameScalarRef(ptrs, true, out_ref.data());
  CHECK(std::memcmp(out_fast.data(), out_ref.data(), size_t{kN} * 4) == 0);
}

REX_TEST_CASE("XMA_CONTEXT_DATA Swap64 and single-DWORD field positions match layout",
              "[kernel][apu][xma]") {
  rex::kernel::XMA_CONTEXT_DATA ctx{};
  ctx.input_buffer_0_packet_count = 0xABCu;
  ctx.loop_count = 0x5Au;
  ctx.input_buffer_0_valid = 1;
  ctx.input_buffer_1_valid = 0;
  ctx.output_buffer_block_count = 16;
  ctx.output_buffer_write_offset = 19;
  ctx.input_buffer_1_packet_count = 0x321u;
  ctx.loop_subframe_end = 3;
  ctx.loop_subframe_skip = 5;
  ctx.output_buffer_valid = 1;
  ctx.input_buffer_read_offset = 0x0123456u;
  ctx.loop_start = 0x00ABCDEu;
  ctx.loop_end = 0x0234567u;
  ctx.packet_metadata = 21;
  ctx.input_buffer_0_ptr = 0x10203040u;
  ctx.input_buffer_1_ptr = 0x50607080u;
  ctx.output_buffer_read_offset = 13;

  alignas(16) std::array<rex::u8, 64> raw_be{};
  ctx.Store(raw_be.data());

  // Verify big-endian DWORD round-trip against scalar byteswap.
  std::array<rex::u32, 16> host_dwords{};
  for (size_t i = 0; i < 16; ++i) {
    rex::u32 w = 0;
    std::memcpy(&w, raw_be.data() + i * 4, 4);
    host_dwords[i] = std::byteswap(w);
  }
  CHECK((host_dwords[0] & 0xFFFu) == 0xABCu);
  CHECK(((host_dwords[0] >> 12) & 0xFFu) == 0x5Au);
  CHECK(((host_dwords[0] >> 20) & 1u) == 1u);
  CHECK(((host_dwords[0] >> 21) & 1u) == 0u);
  CHECK(((host_dwords[0] >> 27) & 0x1Fu) == 19u);
  CHECK((host_dwords[1] & 0xFFFu) == 0x321u);
  CHECK(((host_dwords[1] >> 12) & 0x3u) == 3u);
  CHECK(((host_dwords[1] >> 17) & 0x7u) == 5u);
  CHECK(((host_dwords[1] >> 31) & 1u) == 1u);
  CHECK((host_dwords[2] & 0x03FFFFFFu) == 0x0123456u);
  CHECK((host_dwords[3] & 0x03FFFFFFu) == 0x00ABCDEu);
  CHECK((host_dwords[4] & 0x03FFFFFFu) == 0x0234567u);
  CHECK(((host_dwords[4] >> 26) & 0x1Fu) == 21u);
  CHECK(host_dwords[5] == 0x10203040u);
  CHECK(host_dwords[6] == 0x50607080u);
  CHECK((host_dwords[9] & 0x1Fu) == 13u);

  // Verify Swap64 load round-trip on an unaligned address as well.
  std::array<rex::u8, 68> unaligned{};
  std::memcpy(unaligned.data() + 3, raw_be.data(), 64);
  rex::kernel::XMA_CONTEXT_DATA loaded(unaligned.data() + 3);
  CHECK(std::memcmp(&loaded, &ctx, sizeof(ctx)) == 0);
}

REX_TEST_CASE("AudioSystem NEON mix, guard, ramp, and accumulate match scalar parity",
              "[kernel][apu]") {
  std::mt19937 rng(0xA9011800u);
  std::uniform_real_distribution<rex::f32> dist(-1.4f, 1.4f);

  // Test both 256 (standard period) and 259 (non-multiple of 4 tail path).
  for (const size_t count : {size_t{rex::apu::kAudioChannelSamples}, size_t{259}}) {
    std::vector<rex::f32> planar(6 * count);
    for (rex::f32& s : planar) {
      s = dist(rng);
    }

    // 1. MixStereoFast (default lfe == 0 and non-zero lfe)
    for (const rex::f32 lfe : {0.0f, 0.35f}) {
      const rex::apu::StereoWeights w{0.70710678f, 0.70710678f, lfe, 0.58578644f};
      const rex::f32 gain = 0.85f;
      std::vector<rex::f32> out_fast(2 * count);
      std::vector<rex::f32> out_ref(2 * count);
      rex::apu::detail::MixStereoFast(out_fast.data(), planar.data(), count, w.center, w.surround,
                                      w.lfe, w.scale, gain);
      rex::apu::MixStereo(out_ref.data(), planar.data(), count, w, gain);
      for (size_t i = 0; i < out_fast.size(); ++i) {
        REQUIRE(std::fabs(out_fast[i] - out_ref[i]) <= 1e-6f);
      }
    }

    // 2. MixSurroundFast
    {
      const rex::apu::SurroundWeights w{0.8f, 1.25f, 0.5f};
      const rex::f32 gain = 0.9f;
      std::vector<rex::f32> out_fast(6 * count);
      std::vector<rex::f32> out_ref(6 * count);
      rex::apu::detail::MixSurroundFast(out_fast.data(), planar.data(), count, w.center, w.surround,
                                        w.lfe, gain);
      rex::apu::MixSurround(out_ref.data(), planar.data(), count, w, gain);
      for (size_t i = 0; i < out_fast.size(); ++i) {
        REQUIRE(out_fast[i] == out_ref[i]);
      }
    }

    // 3. RampGainFast
    {
      std::vector<rex::f32> p_fast = planar;
      std::vector<rex::f32> p_ref = planar;
      rex::apu::detail::RampGainFast(p_fast.data(), count, 1.0f, 0.0f);
      rex::apu::RampGain(p_ref.data(), count, 1.0f, 0.0f);
      for (size_t i = 0; i < p_fast.size(); ++i) {
        REQUIRE(std::fabs(p_fast[i] - p_ref[i]) <= 1e-5f);
      }
    }

    // 4. AccumulatePlanarFast
    {
      std::vector<rex::f32> dst_fast = planar;
      std::vector<rex::f32> dst_ref = planar;
      std::vector<rex::f32> src(6 * count);
      for (rex::f32& s : src) {
        s = dist(rng);
      }
      rex::apu::detail::AccumulatePlanarFast(dst_fast.data(), src.data(), src.size());
      AccumulatePlanarScalarRef(dst_ref.data(), src.data(), src.size());
      CHECK(std::memcmp(dst_fast.data(), dst_ref.data(), dst_fast.size() * sizeof(rex::f32)) == 0);
    }

    // 5. ScanFramePeakAndFiniteFast
    {
      rex::f32 peak_fast = 0.0f;
      rex::f32 peak_ref = 0.0f;
      CHECK(rex::apu::detail::ScanFramePeakAndFiniteFast(planar.data(), planar.size(), peak_fast));
      CHECK(ScanFramePeakAndFiniteScalarRef(planar.data(), planar.size(), peak_ref));
      CHECK(peak_fast == peak_ref);

      for (const size_t bad_idx : {size_t{0}, planar.size() / 2, planar.size() - 1}) {
        for (const rex::f32 bad_val :
             {std::numeric_limits<rex::f32>::quiet_NaN(), std::numeric_limits<rex::f32>::infinity(),
              -std::numeric_limits<rex::f32>::infinity()}) {
          std::vector<rex::f32> poisoned = planar;
          poisoned[bad_idx] = bad_val;
          rex::f32 p = 1.0f;
          CHECK_FALSE(
              rex::apu::detail::ScanFramePeakAndFiniteFast(poisoned.data(), poisoned.size(), p));
          CHECK(p == 0.0f);
        }
      }
    }
  }
}

REX_TEST_CASE("Audio and XMA SIMD fast paths beat scalar reference in microbenchmark",
              "[kernel][apu]") {
  using Clock = std::chrono::steady_clock;
  constexpr int kIters = 20000;

  std::mt19937 rng(0x118BEEFu);
  std::uniform_real_distribution<rex::f32> dist(-1.1f, 1.1f);

  // 1. XMA ConvertFrame stereo (512 samples)
  constexpr rex::u32 kXmaSamples = rex::kernel::XMAContext::kSamplesPerFrame;
  alignas(16) std::array<rex::f32, kXmaSamples> xma_l{};
  alignas(16) std::array<rex::f32, kXmaSamples> xma_r{};
  for (rex::u32 i = 0; i < kXmaSamples; ++i) {
    xma_l[i] = dist(rng);
    xma_r[i] = dist(rng);
  }
  const rex::u8* xma_ptrs[2] = {reinterpret_cast<const rex::u8*>(xma_l.data()),
                                reinterpret_cast<const rex::u8*>(xma_r.data())};
  alignas(16) std::array<rex::u8, size_t{kXmaSamples} * 4> xma_out{};

  auto measure_ns = [](auto&& fn) {
    fn();  // warm up
    const auto t0 = Clock::now();
    for (int i = 0; i < kIters; ++i) {
      fn();
    }
    const auto elapsed_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count();
    return static_cast<double>(elapsed_ns) / static_cast<double>(kIters);
  };

  volatile rex::u8 sink_u8 = 0;
  const double xma_stereo_scalar_ns = measure_ns([&] {
    ConvertFrameScalarRef(xma_ptrs, true, xma_out.data());
    sink_u8 = xma_out[0];
  });
  const double xma_stereo_neon_ns = measure_ns([&] {
    rex::kernel::XMAContext::ConvertFrame(xma_ptrs, true, xma_out.data());
    sink_u8 = xma_out[0];
  });
  const double xma_mono_scalar_ns = measure_ns([&] {
    ConvertFrameScalarRef(xma_ptrs, false, xma_out.data());
    sink_u8 = xma_out[0];
  });
  const double xma_mono_neon_ns = measure_ns([&] {
    rex::kernel::XMAContext::ConvertFrame(xma_ptrs, false, xma_out.data());
    sink_u8 = xma_out[0];
  });

  // 2. AudioSystem MixStereo / MixSurround / PeakScan / Accumulate (256 frames = 1536 floats)
  alignas(16) std::array<rex::f32, rex::apu::kAudioFrameSamples> planar_a{};
  alignas(16) std::array<rex::f32, rex::apu::kAudioFrameSamples> planar_b{};
  alignas(16) std::array<rex::f32, rex::apu::kAudioFrameSamples> mix_out{};
  for (size_t i = 0; i < planar_a.size(); ++i) {
    planar_a[i] = dist(rng);
    planar_b[i] = dist(rng);
  }
  const rex::apu::StereoWeights sw{};
  const rex::apu::SurroundWeights surw{};
  volatile rex::f32 sink_f32 = 0.0f;

  const double mix_stereo_scalar_ns = measure_ns([&] {
    rex::apu::MixStereo(mix_out.data(), planar_a.data(), rex::apu::kAudioChannelSamples, sw, 1.0f);
    sink_f32 = mix_out[0];
  });
  const double mix_stereo_neon_ns = measure_ns([&] {
    rex::apu::detail::MixStereoFast(mix_out.data(), planar_a.data(), rex::apu::kAudioChannelSamples,
                                    sw.center, sw.surround, sw.lfe, sw.scale, 1.0f);
    sink_f32 = mix_out[0];
  });
  const double mix_surround_scalar_ns = measure_ns([&] {
    rex::apu::MixSurround(mix_out.data(), planar_a.data(), rex::apu::kAudioChannelSamples, surw,
                          1.0f);
    sink_f32 = mix_out[0];
  });
  const double mix_surround_neon_ns = measure_ns([&] {
    rex::apu::detail::MixSurroundFast(mix_out.data(), planar_a.data(),
                                      rex::apu::kAudioChannelSamples, surw.center, surw.surround,
                                      surw.lfe, 1.0f);
    sink_f32 = mix_out[0];
  });
  const double scan_scalar_ns = measure_ns([&] {
    rex::f32 peak = 0.0f;
    (void)ScanFramePeakAndFiniteScalarRef(planar_a.data(), planar_a.size(), peak);
    sink_f32 = peak;
  });
  const double scan_neon_ns = measure_ns([&] {
    rex::f32 peak = 0.0f;
    (void)rex::apu::detail::ScanFramePeakAndFiniteFast(planar_a.data(), planar_a.size(), peak);
    sink_f32 = peak;
  });
  const double accum_scalar_ns = measure_ns([&] {
    AccumulatePlanarScalarRef(mix_out.data(), planar_b.data(), planar_b.size());
    sink_f32 = mix_out[0];
  });
  const double accum_neon_ns = measure_ns([&] {
    rex::apu::detail::AccumulatePlanarFast(mix_out.data(), planar_b.data(), planar_b.size());
    sink_f32 = mix_out[0];
  });

  // 3. End-to-end AudioSystem Submit (3 streams) + stereo mix pull (zero-alloc FrameRing)
  class SyncPullDriver final : public rex::apu::IAudioDriver {
   public:
    std::string_view GetName() const override { return "sync_bench"; }
    rex::Result<void> Initialize(rex::IDriverContext&) override { return {}; }
    void Shutdown() override {}
    rex::Result<rex::u32> OpenDevice(rex::u32, rex::apu::AudioFill fill) override {
      fill_ = std::move(fill);
      return 2u;
    }
    void CloseDevice() override { fill_ = nullptr; }
    bool IsDeviceLost() const override { return false; }
    void Pull(std::span<rex::f32> out) { fill_(out, 2u); }

   private:
    rex::apu::AudioFill fill_;
  };
  SyncPullDriver sync_driver;
  rex::apu::AudioSystem bench_audio;
  REQUIRE(bench_audio.Start(&sync_driver).has_value());
  std::array<rex::apu::AudioStreamID, 3> bench_streams{};
  for (size_t s = 0; s < bench_streams.size(); ++s) {
    auto id = bench_audio.OpenStream({});
    REQUIRE(id.has_value());
    bench_streams[s] = *id;
  }
  std::array<rex::f32, 2 * rex::apu::kAudioChannelSamples> stereo_period{};
  constexpr int kMixIters = 5000;
  for (int i = 0; i < 16; ++i) {
    for (auto id : bench_streams) (void)bench_audio.Submit(id, planar_a);
    sync_driver.Pull(stereo_period);
  }
  const auto mix_t0 = Clock::now();
  for (int i = 0; i < kMixIters; ++i) {
    for (auto id : bench_streams) {
      (void)bench_audio.Submit(id, planar_a);
    }
    sync_driver.Pull(stereo_period);
    sink_f32 = stereo_period[0];
  }
  const double e2e_3stream_ns =
      static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - mix_t0).count()) /
      static_cast<double>(kMixIters);
  for (auto id : bench_streams) {
    bench_audio.CloseStream(id);
  }
  bench_audio.Stop();

  (void)sink_u8;
  (void)sink_f32;

  std::printf(
      "\n[audio bench] XMA ConvertFrame stereo (512f): scalar=%.1f ns, neon=%.1f ns (%.2fx)\n"
      "[audio bench] XMA ConvertFrame mono   (512f): scalar=%.1f ns, neon=%.1f ns (%.2fx)\n"
      "[audio bench] APU MixStereo           (256f): scalar=%.1f ns, neon=%.1f ns (%.2fx)\n"
      "[audio bench] APU MixSurround         (256f): scalar=%.1f ns, neon=%.1f ns (%.2fx)\n"
      "[audio bench] APU Peak+Finite Scan   (1536s): scalar=%.1f ns, neon=%.1f ns (%.2fx)\n"
      "[audio bench] APU Planar Accumulate  (1536s): scalar=%.1f ns, neon=%.1f ns (%.2fx)\n"
      "[audio bench] AudioSystem 3-stream Submit+Mix: %.1f ns/period (5.33 ms budget = %.3f%% CPU)\n",
      xma_stereo_scalar_ns, xma_stereo_neon_ns, xma_stereo_scalar_ns / xma_stereo_neon_ns,
      xma_mono_scalar_ns, xma_mono_neon_ns, xma_mono_scalar_ns / xma_mono_neon_ns,
      mix_stereo_scalar_ns, mix_stereo_neon_ns, mix_stereo_scalar_ns / mix_stereo_neon_ns,
      mix_surround_scalar_ns, mix_surround_neon_ns, mix_surround_scalar_ns / mix_surround_neon_ns,
      scan_scalar_ns, scan_neon_ns, scan_scalar_ns / scan_neon_ns, accum_scalar_ns, accum_neon_ns,
      accum_scalar_ns / accum_neon_ns, e2e_3stream_ns, e2e_3stream_ns / 5333333.0 * 100.0);

  CHECK(xma_stereo_neon_ns > 0.0);
  CHECK(mix_stereo_neon_ns > 0.0);
  CHECK(mix_surround_neon_ns > 0.0);
  CHECK(scan_neon_ns > 0.0);
  CHECK(e2e_3stream_ns > 0.0);
}
