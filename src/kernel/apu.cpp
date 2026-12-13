#include "kernel/apu.h"
#include "../apu/audio_telemetry.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <thread>
#include <vector>

#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/apu/audio_driver.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/platform/sync.h>
#include <rex/thread_audio.h>

#include "kernel/thread_wait.h"
#include "kernel/audio_credit_pacer.h"
#include "kernel/xma/decoder.h"
#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

constexpr std::chrono::milliseconds kWorkerShutdownTimeout{500};
constexpr u32 kDefaultQueuedFrames = 8;

void DecrementIfAvailable(std::atomic<u32>& count) {
  u32 value = count.load();
  while (value != 0 && !count.compare_exchange_weak(value, value - 1)) {}
}

void FadeOut(std::array<f32, rex::apu::kAudioFrameSamples>& frame) {
  constexpr u32 kSamples = rex::apu::kAudioChannelSamples;
  for (u32 channel = 0; channel < rex::apu::kAudioFrameChannels; ++channel) {
    for (u32 n = 0; n < kSamples; ++n) {
      frame[(channel * kSamples) + n] *=
          static_cast<f32>(kSamples - 1 - n) / static_cast<f32>(kSamples);
    }
  }
}

}  // namespace

APU::APU(TitleRuntime& runtime, rex::apu::IAudioSystem* audio)
    : runtime_(runtime),
      audio_(audio),
      queued_frames_(audio ? audio->GetSettings().max_queued_frames.Get() : kDefaultQueuedFrames) {
  for (u32 i = 0; i < kMaxClients; ++i) {
    semaphores_[i] = platform::Semaphore::Create(0, static_cast<i32>(queued_frames_));
    wait_handles_[i] = semaphores_[i].get();
  }
  shutdown_event_ = platform::Event::CreateAutoResetEvent(false);
  wait_handles_[kMaxClients] = shutdown_event_.get();
  xma_decoder_ = std::make_unique<XMADecoder>(StateOf(runtime).GetFunctionDispatcher());
}

APU::~APU() {
  Shutdown();
}

Result<void> APU::Setup() {
  if (X_STATUS status = xma_decoder_->Setup(); status != X_STATUS_SUCCESS) {
    return Err(StatusError(status));
  }
  worker_running_ = true;
  auto thread = std::make_unique<KernelThread>(runtime_, 128 * 1024, 0, [this]() {
    WorkerMain();
    return 0;
  });
  thread->SetName("Audio Worker");
  auto launched = runtime_.GetThreadRegistry().Launch(std::move(thread));
  if (!launched) {
    worker_running_ = false;
    return std::unexpected(launched.error());
  }
  worker_thread_ = *launched;
  pacer_enabled_ = audio_ && audio_->GetSettings().credit_pacer.Get();
  if (pacer_enabled_) {
    pacer_stop_ = false;
    credit_pacer_ = std::thread([this] {
      REXAPU_INFO("audio credit pacer: {}",
                  rex::thread::SetThreadAudioPriority(
                      runtime_.GetRuntimeSettings().audio_thread_policy.Get()));
      detail::CreditPacerCadence cadence(std::chrono::steady_clock::now());
      auto log_at = cadence.Next() + std::chrono::seconds(10);
      std::array<u64, 1900> lateness_samples{};
      size_t lateness_count = 0;
      for (;;) {
        std::unique_lock lock(pacer_mutex_);
        pacer_wake_.wait_until(lock, cadence.Next(), [this] { return pacer_stop_ || paused_; });
        if (pacer_stop_) break;
        if (paused_) {
          pacer_parked_ = true;
          pacer_wake_.notify_all();
          pacer_wake_.wait(lock, [this] { return pacer_stop_ || !paused_; });
          if (pacer_stop_) break;
          pacer_parked_ = false;
          pacer_wake_.notify_all();
          const auto resumed = std::chrono::steady_clock::now();
          cadence.Resume(resumed);
          log_at = cadence.Next() + std::chrono::seconds(10);
          lateness_count = 0;
          continue;
        }
        lock.unlock();
        const auto now = std::chrono::steady_clock::now();
        const u64 late_us = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::microseconds>(cadence.Lateness(now)).count());
        if (lateness_count < lateness_samples.size()) lateness_samples[lateness_count++] = late_us;
        {
          std::lock_guard client_lock(mutex_);
          for (u32 i = 0; i < kMaxClients; ++i) {
            if (!clients_[i].in_use) continue;
            const u32 depth = queued_frames_by_client_[i].load();
            if (depth > audio_->GetSettings().credit_target_depth.Get()) continue;
            const u32 occupied = depth + available_credits_[i].load() +
                                 callbacks_in_flight_[i].load();
            const u32 count = detail::CreditsForPacerTick(
                depth, occupied, queued_frames_, audio_->GetSettings().credit_target_depth.Get());
            for (u32 n = 0; n < count; ++n) {
              if (!semaphores_[i]->Release(1, nullptr)) break;
              available_credits_[i].fetch_add(1);
              pacer_released_.fetch_add(1);
            }
          }
        }
        if (now >= log_at) {
          auto ordered = lateness_samples;
          std::sort(ordered.begin(), ordered.begin() + lateness_count);
          const u64 p50 = lateness_count ? ordered[(lateness_count - 1) / 2] : 0;
          const u64 p99 = lateness_count ? ordered[(lateness_count - 1) * 99 / 100] : 0;
          REXAPU_INFO("[audio] 10 s: {} guest credits released; pacer wake lateness p50={} us p99={} us",
                      pacer_released_.exchange(0), p50, p99);
          lateness_count = 0;
          log_at = now + std::chrono::seconds(10);
        }
        cadence.Advance(now);
      }
    });
  }
  return Ok();
}

void APU::WorkerMain() {
  auto next_telemetry = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  using Clock = std::chrono::steady_clock;
  std::array<Clock::time_point, kMaxClients> last_callback{};
  std::vector<u64> callback_intervals_us;
  callback_intervals_us.reserve(16'000);
  u64 callback_interval_max_us = 0;
  auto callback_log_at = Clock::now() + std::chrono::seconds(10);
  while (worker_running_) {
    auto result = platform::WaitAny(wait_handles_.data(), wait_handles_.size(), true,
                                    std::chrono::milliseconds(500));
    if (result.first == platform::WaitResult::kFailed) {
      REXAPU_WARN("Audio worker: WaitAny failed");
      continue;
    }

    if (result.first == platform::WaitResult::kSuccess && result.second == kMaxClients) {
      // Decided under park_mutex_, so a SetPaused that gave up cannot leave the worker parked.
      std::unique_lock lock(park_mutex_);
      if (park_requested_) {
        worker_parked_ = true;
        park_cv_.notify_all();
        park_cv_.wait(lock, [this] { return !park_requested_; });
        worker_parked_ = false;
      }
      continue;
    }

    if (result.first == platform::WaitResult::kSuccess) {
      rex::apu::telemetry::GetCounters().PumpWoke();
    }

    bool pumped = false;
    if (result.first == platform::WaitResult::kSuccess) {
      const auto index = result.second;
      if (pacer_enabled_) {
        DecrementIfAvailable(available_credits_[index]);
        callbacks_in_flight_[index].fetch_add(1);
      }
      u32 client_callback;
      u32 client_callback_arg;
      {
        std::lock_guard lock(mutex_);
        client_callback = clients_[index].callback;
        client_callback_arg = clients_[index].wrapped_callback_arg;
      }
      if (client_callback) {
        const auto callback_now = Clock::now();
        if (last_callback[index] != Clock::time_point{}) {
          const u64 interval_us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
              callback_now - last_callback[index]).count());
          callback_intervals_us.push_back(interval_us);
          callback_interval_max_us = std::max(callback_interval_max_us, interval_us);
        }
        last_callback[index] = callback_now;
        REX_PROFILE_SCOPE_TEXT("apu", "rex::kernel::APU->client_callback");
        u64 args[] = {client_callback_arg};
        StateOf(runtime_).GetFunctionDispatcher()->Execute(
            KernelThread::GetCallingThread()->GetThreadState(), client_callback, args,
            std::size(args));
        rex::apu::telemetry::GetCounters().Callback();
      }
      if (pacer_enabled_) callbacks_in_flight_[index].fetch_sub(1);
      pumped = true;
    }

    const auto now = Clock::now();
    if (now >= callback_log_at) {
      if (!callback_intervals_us.empty()) {
        std::sort(callback_intervals_us.begin(), callback_intervals_us.end());
        const u64 p50 = callback_intervals_us[(callback_intervals_us.size() - 1) / 2];
        const u64 p99 = callback_intervals_us[(callback_intervals_us.size() - 1) * 99 / 100];
        REXAPU_INFO("[audio] 10 s: guest callback interval n={} p50={} us p99={} us max={} us",
                    callback_intervals_us.size(), p50, p99, callback_interval_max_us);
      } else {
        REXAPU_INFO("[audio] 10 s: no guest audio callbacks");
      }
      callback_intervals_us.clear();
      callback_interval_max_us = 0;
      callback_log_at = now + std::chrono::seconds(10);
    }

    if (!worker_running_) {
      break;
    }

    if (!pumped) {
      REX_PROFILE_SCOPE_TEXT("apu", "Sleep");
      platform::SleepFor(std::chrono::milliseconds(500));
    }
    if (const auto telemetry_now = Clock::now(); telemetry_now >= next_telemetry) {
      const auto stats = rex::apu::telemetry::GetCounters().Take();
      std::string wake_times, starve_times;
      for (size_t i = 0; i < stats.wake_count; ++i) {
        if (i) wake_times += ',';
        wake_times += std::to_string(stats.wake_uptime_us[i]);
      }
      for (size_t i = 0; i < stats.starved_count; ++i) {
        if (i) starve_times += ',';
        starve_times += std::to_string(stats.starved_uptime_us[i]);
      }
      REXAPU_INFO("[audio] callbacks={} frames_pulled={} starved_periods={} pump_wake_late_p50_us={} pump_wake_late_p99_us={} wake_uptime_us={} starved_uptime_us={}",
                  stats.callbacks, stats.frames_pulled, stats.starved_periods,
                  stats.wake_p50_us, stats.wake_p99_us, wake_times, starve_times);
      next_telemetry = telemetry_now + std::chrono::seconds(10);
    }
  }
  worker_running_ = false;
}

void APU::StopWorker() {
  {
    // Stored under the pacer's lock, or a pacer between its wait check and its sleep misses it.
    std::lock_guard pacer_lock(pacer_mutex_);
    pacer_stop_ = true;
  }
  pacer_wake_.notify_all();
  if (credit_pacer_.joinable()) credit_pacer_.join();
  {
    std::lock_guard pause_lock(pause_mutex_);
    if (worker_running_) {
      xma_decoder_->Shutdown();
      worker_running_ = false;
      shutdown_event_->Set();
    }
    paused_ = false;
    {
      std::lock_guard lock(park_mutex_);
      park_requested_ = false;
    }
    park_cv_.notify_all();
  }
  if (worker_thread_) {
    {
      if (ThreadPin pin = runtime_.GetThreadRegistry().FindByHandle(worker_thread_)) {
        pin->RequestStop();
        std::array<ThreadPin, 1> threads{std::move(pin)};
        WaitForThreadsToStop(threads, kWorkerShutdownTimeout, [](const ThreadPin&) {
          REXAPU_WARN("Audio worker still running after {} ms", kWorkerShutdownTimeout.count());
        });
      }
    }
    CloseOwned(runtime_.GetObjectTable(), worker_thread_);
    worker_thread_ = 0;
  }
}

void APU::Shutdown() {
  StopWorker();
  std::lock_guard lock(mutex_);
  for (Client& client : clients_) {
    if (!client.in_use) {
      continue;
    }
    audio_->CloseStream(client.stream);
    if (client.wrapped_callback_arg) {
      StateOf(runtime_).GetAddressSpace()->SystemHeapFree(client.wrapped_callback_arg);
    }
    client = {};
  }
}

Result<u32> APU::RegisterClient(u32 callback, u32 callback_arg) {
  if (!audio_) {
    REXAPU_ERROR("the program has no audio system, a render client is refused");
    return Err<u32>(StatusError(X_STATUS_UNSUCCESSFUL));
  }
  std::lock_guard lock(mutex_);
  auto free = std::ranges::find_if(clients_, [](const Client& c) { return !c.in_use; });
  if (free == clients_.end()) {
    return Err<u32>(StatusError(X_STATUS_NO_MEMORY));
  }
  const u32 index = static_cast<u32>(free - clients_.begin());
  platform::Semaphore* semaphore = semaphores_[index].get();
  auto stream = audio_->OpenStream([this, semaphore, index] {
    rex::apu::telemetry::GetCounters().PumpRequested();
      if (pacer_enabled_) queued_frames_by_client_[index].fetch_sub(1);
    if (!pacer_enabled_) {
      semaphore->Release(1, nullptr);
    }
  });
  if (!stream) {
    REXAPU_ERROR("the audio system refused a stream, {}", stream.error().message);
    return Err<u32>(StatusError(X_STATUS_UNSUCCESSFUL));
  }
  queued_frames_by_client_[index] = 0;
  available_credits_[index] = 0;
  callbacks_in_flight_[index] = 0;
  const u32 ptr = StateOf(runtime_).GetAddressSpace()->SystemHeapAlloc(0x4);
  *StateOf(runtime_).GetAddressSpace()->TranslateVirtual<be_u32*>(ptr) = callback_arg;
  *free = {*stream, callback, callback_arg, ptr, true};
  if (!pacer_enabled_) {
    available_credits_[index] = queued_frames_;
    semaphore->Release(static_cast<i32>(queued_frames_), nullptr);
  }
  return index;
}

void APU::UnregisterClient(u32 index) {
  REX_PROFILE_SCOPE("apu");
  std::lock_guard lock(mutex_);
  if (index >= kMaxClients || !clients_[index].in_use) {
    return;
  }
  audio_->CloseStream(clients_[index].stream);
  StateOf(runtime_).GetAddressSpace()->SystemHeapFree(clients_[index].wrapped_callback_arg);
  clients_[index] = {};
  queued_frames_by_client_[index] = 0;
  available_credits_[index] = 0;
  platform::Semaphore* semaphore = semaphores_[index].get();
  while (platform::Wait(semaphore, false, std::chrono::milliseconds(0)) ==
         platform::WaitResult::kSuccess) {}
}

void APU::SubmitFrame(u32 index, u32 samples_ptr) {
  REX_PROFILE_SCOPE("apu");
  std::lock_guard lock(mutex_);
  if (index >= kMaxClients || !clients_[index].in_use) {
    return;
  }
  Client& client = clients_[index];
  const bool silenced = silenced_.load(std::memory_order_acquire);
  std::array<f32, rex::apu::kAudioFrameSamples> frame{};
  if (!silenced || !client.faded) {
    const auto* samples =
        StateOf(runtime_).GetAddressSpace()->TranslateVirtual<const be_f32*>(samples_ptr);
    for (size_t i = 0; i < frame.size(); ++i) {
      frame[i] = samples[i];
    }
    if (silenced) {
      FadeOut(frame);
      client.faded = true;
    }
  }
  if (pacer_enabled_) queued_frames_by_client_[index].fetch_add(1);
  if (auto submitted = audio_->Submit(client.stream, frame); !submitted) {
    if (pacer_enabled_) queued_frames_by_client_[index].fetch_sub(1);
    if (!client.refused_logged) {
      client.refused_logged = true;
      REXAPU_WARN("the audio system refused a frame for client {}, {}", index,
                  submitted.error().message);
    }
  }
}

void APU::Silence() {
  silenced_.store(true, std::memory_order_release);
}

u32 APU::GetOutputChannels() const {
  return audio_ ? audio_->GetOutputChannels() : 2;
}

bool APU::SetPaused(bool paused) {
  std::lock_guard pause_lock(pause_mutex_);
  if (paused_ == paused) {
    return true;
  }
  {
    std::lock_guard pacer_lock(pacer_mutex_);
    paused_ = paused;
  }
  pacer_wake_.notify_all();
  if (paused && credit_pacer_.joinable()) {
    std::unique_lock pacer_lock(pacer_mutex_);
    pacer_wake_.wait(pacer_lock, [this] { return pacer_parked_ || pacer_stop_; });
  }
  if (paused) {
    if (worker_running_) {
      std::unique_lock lock(park_mutex_);
      park_requested_ = true;
      shutdown_event_->Set();
      if (!park_cv_.wait_for(lock, kParkTimeout, [this] { return worker_parked_; })) {
        // The worker is inside a title callback that waits on the title: undo the pause.
        park_requested_ = false;
        lock.unlock();
        {
          std::lock_guard pacer_lock(pacer_mutex_);
          paused_ = false;
        }
        pacer_wake_.notify_all();
        REXAPU_WARN("the audio worker stayed in a title callback for {} s; audio was not paused",
                    kParkTimeout.count());
        return false;
      }
    }
    xma_decoder_->Pause();
  } else {
    {
      std::lock_guard lock(park_mutex_);
      park_requested_ = false;
    }
    park_cv_.notify_all();
    xma_decoder_->Resume();
  }
  return true;
}

u32 APU::CountCredits(u32 index) {
  platform::Semaphore* semaphore = semaphores_[index].get();
  u32 count = 0;
  while (platform::Wait(semaphore, false, std::chrono::milliseconds(0)) ==
         platform::WaitResult::kSuccess) {
    ++count;
    DecrementIfAvailable(available_credits_[index]);
  }
  if (count > 0) {
    semaphore->Release(static_cast<i32>(count), nullptr);
    available_credits_[index].fetch_add(count);
  }
  return count;
}

bool APU::TakeCredit(u32 index) {
  if (platform::Wait(semaphores_[index].get(), false, std::chrono::milliseconds(0)) !=
      platform::WaitResult::kSuccess) {
    return false;
  }
  DecrementIfAvailable(available_credits_[index]);
  return true;
}

}  // namespace rex::kernel

namespace rex::kernel {

std::vector<APU::ClientRecord> APU::SaveClients() {
  std::lock_guard lock(mutex_);
  std::vector<ClientRecord> out;
  for (u32 i = 0; i < kMaxClients; ++i) {
    if (clients_[i].in_use) {
      out.push_back({i, clients_[i].callback, clients_[i].callback_arg,
                     clients_[i].wrapped_callback_arg});
    }
  }
  return out;
}

void APU::RetireClientHostStateLocked(u32 index) {
  if (audio_) {
    audio_->CloseStream(clients_[index].stream);
  }
  clients_[index] = {};
  queued_frames_by_client_[index] = 0;
  available_credits_[index] = 0;
  callbacks_in_flight_[index] = 0;
  platform::Semaphore* semaphore = semaphores_[index].get();
  while (platform::Wait(semaphore, false, std::chrono::milliseconds(0)) ==
         platform::WaitResult::kSuccess) {}
}

void APU::RetireClientsForRestore() {
  std::lock_guard lock(mutex_);
  for (u32 i = 0; i < kMaxClients; ++i) {
    if (clients_[i].in_use) {
      RetireClientHostStateLocked(i);
    }
  }
}

bool APU::RestoreClients(const std::vector<ClientRecord>& clients) {
  if (!audio_ && !clients.empty()) {
    return false;
  }
  std::lock_guard lock(mutex_);
  std::array<bool, kMaxClients> keep{};
  for (const ClientRecord& record : clients) {
    if (record.index >= kMaxClients || keep[record.index]) {
      return false;
    }
    keep[record.index] = true;
  }
  for (u32 i = 0; i < kMaxClients; ++i) {
    if (clients_[i].in_use && !keep[i]) {
      // Never free abandoned wrapped_callback_arg in the restored guest heap.
      RetireClientHostStateLocked(i);
    }
  }
  for (const ClientRecord& record : clients) {
    if (clients_[record.index].in_use) {
      // A load in the same process: the stream is already open; only the callback is the title's.
      Client& client = clients_[record.index];
      client.callback = record.callback;
      client.callback_arg = record.callback_arg;
      client.wrapped_callback_arg = record.wrapped_callback_arg;
      client.refused_logged = false;
      continue;
    }
    platform::Semaphore* semaphore = semaphores_[record.index].get();
    const u32 index = record.index;
    auto stream = audio_->OpenStream([this, semaphore, index] {
      rex::apu::telemetry::GetCounters().PumpRequested();
      if (pacer_enabled_) queued_frames_by_client_[index].fetch_sub(1);
      if (!pacer_enabled_) {
        semaphore->Release(1, nullptr);
      }
    });
    if (!stream) {
      return false;
    }
    queued_frames_by_client_[index] = 0;
    available_credits_[index] = 0;
    callbacks_in_flight_[index] = 0;
    clients_[record.index] = {*stream, record.callback, record.callback_arg,
                              record.wrapped_callback_arg, true};
    if (!pacer_enabled_) {
      available_credits_[index] = queued_frames_;
      semaphore->Release(static_cast<i32>(queued_frames_), nullptr);
    }
  }
  return true;
}

}  // namespace rex::kernel
