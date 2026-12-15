#include "kernel/apu.h"
#include "../apu/audio_telemetry.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <cerrno>
#include <sys/event.h>
#include <unistd.h>
#endif

#include <rex/platform/perf.h>
#include <rex/platform/process.h>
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

bool AudioVerboseLog() {
  static const bool enabled = [] {
    return rex::apu::telemetry::IsVerboseLogEnv(
        rex::platform::GetEnvironmentValue("REX_AUDIO_VERBOSE_LOG"));
  }();
  return enabled;
}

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

#if defined(__APPLE__)
constexpr uint64_t kWakeUserIdent = 1;
constexpr uint64_t kWakeTimerIdent = 2;

int CreateStrictWakeQueue() {
  const int kq = kqueue();
  if (kq < 0) {
    return -1;
  }
  struct kevent64_s ev{};
  ev.ident = kWakeUserIdent;
  ev.filter = EVFILT_USER;
  ev.flags = EV_ADD | EV_CLEAR;
  if (kevent64(kq, &ev, 1, nullptr, 0, 0, nullptr) < 0) {
    close(kq);
    return -1;
  }
  return kq;
}

void CloseStrictWakeQueue(int& kq) {
  if (kq >= 0) {
    close(kq);
    kq = -1;
  }
}

void TriggerStrictWakeQueue(int kq) {
  if (kq < 0) {
    return;
  }
  struct kevent64_s ev{};
  ev.ident = kWakeUserIdent;
  ev.filter = EVFILT_USER;
  ev.fflags = NOTE_TRIGGER;
  kevent64(kq, &ev, 1, nullptr, 0, 0, nullptr);
}

// Waits until `deadline` using EVFILT_TIMER + NOTE_CRITICAL (immune to XNU App Nap / background
// timer coalescing, unlike pthread_cond_timedwait and mach_wait_until under background QoS) or
// until `should_stop()` becomes true. Returns true if interrupted by `should_stop()`.
template <typename StopPred>
bool WaitStrictUntil(int kq, std::chrono::steady_clock::time_point deadline,
                     StopPred&& should_stop) {
  for (;;) {
    if (should_stop()) {
      return true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    const int64_t remaining_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
    if (remaining_ns <= 0) {
      return false;
    }
    struct kevent64_s change{};
    change.ident = kWakeTimerIdent;
    change.filter = EVFILT_TIMER;
    change.flags = EV_ADD | EV_ONESHOT;
    change.fflags = NOTE_CRITICAL | NOTE_NSECONDS;
    change.data = remaining_ns;
    struct kevent64_s events[2]{};
    const int n = kevent64(kq, &change, 1, events, 2, 0, nullptr);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return should_stop();
    }
    if (should_stop()) {
      struct kevent64_s del{};
      del.ident = kWakeTimerIdent;
      del.filter = EVFILT_TIMER;
      del.flags = EV_DELETE;
      kevent64(kq, &del, 1, nullptr, 0, 0, nullptr);
      return true;
    }
    for (int i = 0; i < n; ++i) {
      if (events[i].filter == EVFILT_TIMER) {
        return false;
      }
    }
    // A latched EVFILT_USER from an earlier pause/resume cycle was cleared; continue waiting.
  }
}
#endif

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
#if defined(__APPLE__)
  worker_wake_kq_ = CreateStrictWakeQueue();
  pacer_wake_kq_ = CreateStrictWakeQueue();
#endif
}

APU::~APU() {
  Shutdown();
#if defined(__APPLE__)
  CloseStrictWakeQueue(worker_wake_kq_);
  CloseStrictWakeQueue(pacer_wake_kq_);
#endif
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
#if defined(__APPLE__)
        if (pacer_wake_kq_ >= 0) {
          WaitStrictUntil(pacer_wake_kq_, cadence.Next(), [this] {
            return pacer_stop_.load(std::memory_order_acquire) ||
                   paused_.load(std::memory_order_acquire);
          });
        } else {
          std::unique_lock lock(pacer_mutex_);
          pacer_wake_.wait_until(lock, cadence.Next(), [this] { return pacer_stop_ || paused_; });
        }
        std::unique_lock lock(pacer_mutex_);
#else
        std::unique_lock lock(pacer_mutex_);
        pacer_wake_.wait_until(lock, cadence.Next(), [this] { return pacer_stop_ || paused_; });
#endif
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
  rex::thread::SetAudioDispatchThread(true);
  const rex::ScopeGuard clear_audio_dispatch([] { rex::thread::SetAudioDispatchThread(false); });
  auto next_telemetry = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  using Clock = std::chrono::steady_clock;
  std::array<Clock::time_point, kMaxClients> last_callback{};
  std::array<detail::CallbackDispatchPacer, kMaxClients> callback_pacers{};
  std::array<u64, kMaxClients> seen_epochs{};
  std::vector<u64> callback_intervals_us;
  callback_intervals_us.reserve(16'000);
  u64 callback_interval_max_us = 0;
  u64 hold_count = 0;
  u64 hold_total_us = 0;
  u64 hold_max_us = 0;
  u64 hold_expired = 0;
  auto callback_log_at = Clock::now() + std::chrono::seconds(10);

  auto return_credit_and_park = [&](size_t index, u64 epoch) {
    {
      std::lock_guard lock(mutex_);
      if (clients_[index].in_use &&
          dispatch_epoch_[index].load(std::memory_order_acquire) == epoch) {
        semaphores_[index]->Release(1, nullptr);
        if (pacer_enabled_) {
          available_credits_[index].fetch_add(1);
        }
      }
    }
    if (pacer_enabled_) {
      callbacks_in_flight_[index].fetch_sub(1);
    }
    std::unique_lock lock(park_mutex_);
    if (park_requested_ && worker_running_) {
      worker_parked_ = true;
      park_cv_.notify_all();
      park_cv_.wait(lock, [this] { return !park_requested_; });
      worker_parked_ = false;
      for (auto& pacer : callback_pacers) {
        pacer.Reset();
      }
    }
  };

  size_t rr_cursor = 0;
  std::array<platform::WaitHandle*, kMaxClients + 1> wait_order{};
  std::array<size_t, kMaxClients + 1> wait_indices{};

  while (worker_running_) {
    // Check shutdown/park first, then rotate across clients round-robin so a busy client
    // with ready credits (e.g. client 0) cannot starve higher-index clients forever.
    wait_order[0] = wait_handles_[kMaxClients];
    wait_indices[0] = kMaxClients;
    for (size_t i = 0; i < kMaxClients; ++i) {
      const size_t client_idx = (rr_cursor + i) % kMaxClients;
      wait_order[1 + i] = wait_handles_[client_idx];
      wait_indices[1 + i] = client_idx;
    }
    auto result = platform::WaitAny(wait_order.data(), wait_order.size(), true,
                                    std::chrono::milliseconds(500));
    if (result.first == platform::WaitResult::kFailed) {
      REXAPU_WARN("Audio worker: WaitAny failed");
      continue;
    }
    if (result.first == platform::WaitResult::kSuccess) {
      result.second = wait_indices[result.second];
    }

    if (result.first == platform::WaitResult::kSuccess && result.second == kMaxClients) {
      // Decided under park_mutex_, so a SetPaused that gave up cannot leave the worker parked.
      std::unique_lock lock(park_mutex_);
      if (park_requested_) {
        worker_parked_ = true;
        park_cv_.notify_all();
        park_cv_.wait(lock, [this] { return !park_requested_; });
        worker_parked_ = false;
        for (auto& pacer : callback_pacers) {
          pacer.Reset();
        }
      }
      continue;
    }

    if (result.first == platform::WaitResult::kSuccess) {
      rex::apu::telemetry::GetCounters().PumpWoke();
    }

    bool pumped = false;
    if (result.first == platform::WaitResult::kSuccess) {
      const auto index = result.second;
      rr_cursor = (index + 1) % kMaxClients;
      if (pacer_enabled_) {
        DecrementIfAvailable(available_credits_[index]);
        callbacks_in_flight_[index].fetch_add(1);
      }
      const u64 epoch = dispatch_epoch_[index].load(std::memory_order_acquire);
      if (epoch != seen_epochs[index]) {
        callback_pacers[index].Reset();
        seen_epochs[index] = epoch;
      }
      u32 client_callback = 0;
      u32 client_callback_arg = 0;
      {
        std::lock_guard lock(mutex_);
        if (clients_[index].in_use) {
          client_callback = clients_[index].callback;
          client_callback_arg = clients_[index].wrapped_callback_arg;
        }
      }
      if (client_callback) {
        const auto wait_now = Clock::now();
        const auto deadline = callback_pacers[index].NextDeadline(
            wait_now, queued_frames_by_client_[index].load(std::memory_order_relaxed));
        if (deadline > wait_now) {
          bool interrupted = false;
#if defined(__APPLE__)
          if (worker_wake_kq_ >= 0) {
            interrupted = WaitStrictUntil(worker_wake_kq_, deadline, [this] {
              return !worker_running_.load(std::memory_order_acquire) ||
                     park_requested_atomic_.load(std::memory_order_acquire);
            });
          } else {
            std::unique_lock lock(park_mutex_);
            interrupted = park_cv_.wait_until(
                lock, deadline, [this] { return !worker_running_.load() || park_requested_; });
          }
#else
          {
            std::unique_lock lock(park_mutex_);
            interrupted = park_cv_.wait_until(
                lock, deadline, [this] { return !worker_running_.load() || park_requested_; });
          }
#endif
          if (interrupted) {
            return_credit_and_park(index, epoch);
            continue;
          }
          // Re-check client state after waiting in case it was unregistered or restored.
          std::lock_guard lock(mutex_);
          if (!clients_[index].in_use ||
              dispatch_epoch_[index].load(std::memory_order_acquire) != epoch) {
            client_callback = 0;
          } else {
            client_callback = clients_[index].callback;
            client_callback_arg = clients_[index].wrapped_callback_arg;
          }
        }
      }
      if (client_callback) {
        const u32 hold_cap_us = audio_ ? audio_->GetSettings().dispatch_hold_us.Get() : 0;
        if (hold_cap_us > 0) {
          auto stop_check = [](void* ctx) -> bool {
            const auto* self = static_cast<const APU*>(ctx);
            return !self->worker_running_.load(std::memory_order_relaxed) ||
                   self->park_requested_atomic_.load(std::memory_order_relaxed);
          };
          const auto hold = rex::thread::HoldForAudioFeeders(hold_cap_us, stop_check, this);
          if (hold.held_us) {
            ++hold_count;
            hold_total_us += hold.held_us;
            hold_max_us = std::max(hold_max_us, u64{hold.held_us});
            hold_expired += hold.expired ? 1u : 0u;
          }
          if (!worker_running_.load(std::memory_order_relaxed) ||
              park_requested_atomic_.load(std::memory_order_relaxed)) {
            return_credit_and_park(index, epoch);
            continue;
          }
        }
        const auto callback_now = Clock::now();
        if (last_callback[index] != Clock::time_point{}) {
          const u64 interval_us = static_cast<u64>(
              std::chrono::duration_cast<std::chrono::microseconds>(callback_now -
                                                                    last_callback[index])
                  .count());
          callback_intervals_us.push_back(interval_us);
          callback_interval_max_us = std::max(callback_interval_max_us, interval_us);
        }
        last_callback[index] = callback_now;
        REX_PROFILE_SCOPE_TEXT("apu", "rex::kernel::APU->client_callback");
        u64 args[] = {client_callback_arg};
        StateOf(runtime_).GetFunctionDispatcher()->Execute(
            KernelThread::GetCallingThread()->GetThreadState(), client_callback, args,
            std::size(args));
        const auto callback_end = Clock::now();
        callback_pacers[index].RecordCallback(
            callback_now, callback_end,
            queued_frames_by_client_[index].load(std::memory_order_relaxed));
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
      if (hold_count) {
        REXAPU_INFO("[audio] 10 s: {} feeder(s); render pass held {} times ({} us total, max {} us, {} cap)",
                    rex::thread::AudioFeederCount(), hold_count, hold_total_us, hold_max_us,
                    hold_expired);
      }
      hold_count = hold_total_us = hold_max_us = hold_expired = 0;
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
      if (AudioVerboseLog()) {
        REXAPU_INFO("{}", rex::apu::telemetry::FormatVerboseTelemetryLine(stats));
      } else if (::rex::log::apu.IsEnabled(::rex::log::Level::kDebug)) {
        REXAPU_DEBUG("{}", rex::apu::telemetry::FormatVerboseTelemetryLine(stats));
      }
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
#if defined(__APPLE__)
  TriggerStrictWakeQueue(pacer_wake_kq_);
#endif
  if (credit_pacer_.joinable()) credit_pacer_.join();
  {
    std::lock_guard pause_lock(pause_mutex_);
    if (xma_decoder_) {
      xma_decoder_->Shutdown();
    }
    if (worker_running_) {
      worker_running_ = false;
      shutdown_event_->Set();
#if defined(__APPLE__)
      TriggerStrictWakeQueue(worker_wake_kq_);
#endif
    }
    paused_ = false;
    {
      std::lock_guard lock(park_mutex_);
      park_requested_ = false;
      park_requested_atomic_.store(false, std::memory_order_release);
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
    DecrementIfAvailable(queued_frames_by_client_[index]);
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
  dispatch_epoch_[index].fetch_add(1, std::memory_order_release);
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
  dispatch_epoch_[index].fetch_add(1, std::memory_order_release);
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
  queued_frames_by_client_[index].fetch_add(1);
  if (auto submitted = audio_->Submit(client.stream, frame); !submitted) {
    DecrementIfAvailable(queued_frames_by_client_[index]);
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
#if defined(__APPLE__)
  TriggerStrictWakeQueue(pacer_wake_kq_);
#endif
  if (paused && credit_pacer_.joinable()) {
    std::unique_lock pacer_lock(pacer_mutex_);
    pacer_wake_.wait(pacer_lock, [this] { return pacer_parked_ || pacer_stop_; });
  }
  if (paused) {
    if (worker_running_) {
      std::unique_lock lock(park_mutex_);
      park_requested_ = true;
      park_requested_atomic_.store(true, std::memory_order_release);
      shutdown_event_->Set();
      park_cv_.notify_all();
#if defined(__APPLE__)
      TriggerStrictWakeQueue(worker_wake_kq_);
#endif
      if (!park_cv_.wait_for(lock, kParkTimeout, [this] { return worker_parked_; })) {
        // The worker is inside a title callback that waits on the title: undo the pause.
        park_requested_ = false;
        park_requested_atomic_.store(false, std::memory_order_release);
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
      park_requested_atomic_.store(false, std::memory_order_release);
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
  dispatch_epoch_[index].fetch_add(1, std::memory_order_release);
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
      dispatch_epoch_[record.index].fetch_add(1, std::memory_order_release);
      continue;
    }
    platform::Semaphore* semaphore = semaphores_[record.index].get();
    const u32 index = record.index;
    auto stream = audio_->OpenStream([this, semaphore, index] {
      rex::apu::telemetry::GetCounters().PumpRequested();
      DecrementIfAvailable(queued_frames_by_client_[index]);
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
    dispatch_epoch_[index].fetch_add(1, std::memory_order_release);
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
