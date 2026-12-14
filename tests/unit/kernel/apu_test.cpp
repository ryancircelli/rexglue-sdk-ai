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
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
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

#include "../kernel/kernel_fixture.h"
#include "pull_device.h"
#include "kernel/apu.h"
#include "kernel/audio_credit_pacer.h"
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
