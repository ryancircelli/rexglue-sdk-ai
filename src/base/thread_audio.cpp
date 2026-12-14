// SPDX-License-Identifier: 0BSD
// Audio feeder tracking and low-overhead render-pass hold (see include/rex/thread_audio.h).

#include <rex/thread_audio.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <cerrno>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/event.h>
#include <unistd.h>
#endif

namespace rex::thread {
namespace {

struct Feeder {
  std::atomic<int> wait_depth{0};
  std::atomic<uint64_t> wake_epoch{1};
  std::atomic<bool> alive{true};
#if defined(__APPLE__)
  mach_port_t port = MACH_PORT_NULL;
#endif
  std::atomic<uint64_t> last_cpu_us{~0ull};
  std::atomic<uint64_t> observed_wake_epoch{0};
};

std::mutex g_mutex;
std::vector<std::weak_ptr<Feeder>> g_feeders;
std::atomic<int64_t> g_out_of_wait_feeders{0};

struct ThreadFeederSlot {
  std::shared_ptr<Feeder> feeder;

  void Release() {
    if (!feeder) {
      return;
    }
    if (feeder->alive.exchange(false, std::memory_order_acq_rel)) {
      if (feeder->wait_depth.load(std::memory_order_acquire) == 0) {
        g_out_of_wait_feeders.fetch_sub(1, std::memory_order_release);
      }
    }
    feeder.reset();
  }

  ~ThreadFeederSlot() { Release(); }
};

thread_local ThreadFeederSlot t_feeder;
thread_local bool t_audio_dispatch = false;

#if defined(__APPLE__)
struct ThreadStrictTimer {
  int kq = -1;
  ~ThreadStrictTimer() {
    if (kq >= 0) {
      close(kq);
      kq = -1;
    }
  }
  void SleepUs(uint64_t us) {
    if (kq < 0) {
      kq = kqueue();
    }
    if (kq >= 0) {
      struct kevent64_s ev{};
      ev.ident = 1;
      ev.filter = EVFILT_TIMER;
      ev.flags = EV_ADD | EV_ONESHOT;
      ev.fflags = NOTE_CRITICAL | NOTE_NSECONDS;
      ev.data = static_cast<int64_t>(us * 1000ull);
      struct kevent64_s out{};
      if (kevent64(kq, &ev, 1, &out, 1, 0, nullptr) >= 0 || errno == EINTR) {
        return;
      }
    }
    std::this_thread::sleep_for(std::chrono::microseconds(us));
  }
};

thread_local ThreadStrictTimer t_strict_timer;

bool QueryThread(mach_port_t port, uint64_t* cpu_us, bool* runnable) {
  thread_basic_info_data_t info{};
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  if (thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) !=
      KERN_SUCCESS) {
    return false;
  }
  *cpu_us =
      static_cast<uint64_t>(info.user_time.seconds + info.system_time.seconds) * 1'000'000ull +
      static_cast<uint64_t>(info.user_time.microseconds) +
      static_cast<uint64_t>(info.system_time.microseconds);
  *runnable = info.run_state == TH_STATE_RUNNING;
  return true;
}
#endif

}  // namespace

GuestWaitScope::GuestWaitScope() {
  if (Feeder* f = t_feeder.feeder.get(); f && f->alive.load(std::memory_order_acquire)) {
    if (f->wait_depth.fetch_add(1, std::memory_order_acq_rel) == 0) {
      g_out_of_wait_feeders.fetch_sub(1, std::memory_order_release);
    }
  }
}

GuestWaitScope::~GuestWaitScope() {
  if (Feeder* f = t_feeder.feeder.get(); f && f->alive.load(std::memory_order_acquire)) {
    int prev = f->wait_depth.load(std::memory_order_relaxed);
    while (prev > 0 &&
           !f->wait_depth.compare_exchange_weak(prev, prev - 1, std::memory_order_acq_rel)) {}
    if (prev == 1) {
      f->wake_epoch.fetch_add(1, std::memory_order_release);
      g_out_of_wait_feeders.fetch_add(1, std::memory_order_release);
    }
  }
}

void SetAudioDispatchThread(bool active) {
  t_audio_dispatch = active;
}

bool OnAudioDispatchThread() {
  return t_audio_dispatch;
}

void NoteAudioFeeder() {
  if (t_feeder.feeder) {
    return;
  }
  auto feeder = std::make_shared<Feeder>();
#if defined(__APPLE__)
  feeder->port = pthread_mach_thread_np(pthread_self());
#endif
  t_feeder.feeder = feeder;
  g_out_of_wait_feeders.fetch_add(1, std::memory_order_release);
  std::lock_guard<std::mutex> lock(g_mutex);
  std::erase_if(g_feeders, [](const std::weak_ptr<Feeder>& weak) {
    auto sp = weak.lock();
    return !sp || !sp->alive.load(std::memory_order_acquire);
  });
  g_feeders.emplace_back(std::move(feeder));
}

void ReleaseAudioFeeder() {
  t_feeder.Release();
}

size_t AudioFeederCount() {
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t count = 0;
  std::erase_if(g_feeders, [&count](const std::weak_ptr<Feeder>& weak) {
    auto sp = weak.lock();
    if (!sp || !sp->alive.load(std::memory_order_acquire)) {
      return true;
    }
    ++count;
    return false;
  });
  return count;
}

AudioHoldResult HoldForAudioFeeders(uint32_t cap_us, bool (*should_stop)(void*), void* stop_ctx) {
  AudioHoldResult result;
#if defined(__APPLE__)
  if (cap_us == 0 || g_out_of_wait_feeders.load(std::memory_order_acquire) <= 0) {
    return result;
  }
  struct ActiveFeeder {
    std::shared_ptr<Feeder> feeder;
    uint64_t start_epoch = 0;
    uint64_t start_cpu = 0;
    bool initialized = false;
  };
  std::array<ActiveFeeder, 32> stack_feeders{};
  size_t stack_count = 0;
  std::vector<ActiveFeeder> overflow_feeders;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::erase_if(g_feeders, [&](const std::weak_ptr<Feeder>& weak) {
      auto sp = weak.lock();
      if (!sp || !sp->alive.load(std::memory_order_acquire)) {
        return true;
      }
      if (sp->wait_depth.load(std::memory_order_acquire) == 0) {
        if (stack_count < stack_feeders.size()) {
          stack_feeders[stack_count++].feeder = std::move(sp);
        } else {
          overflow_feeders.push_back(ActiveFeeder{std::move(sp), 0, 0, false});
        }
      }
      return false;
    });
  }
  if (stack_count == 0 && overflow_feeders.empty()) {
    return result;
  }

  const auto start = std::chrono::steady_clock::now();
  const auto deadline = start + std::chrono::microseconds(cap_us);

  auto check_feeder = [](ActiveFeeder& af) -> bool {
    Feeder& f = *af.feeder;
    if (!f.alive.load(std::memory_order_acquire) ||
        f.wait_depth.load(std::memory_order_acquire) > 0) {
      return false;
    }
    uint64_t cpu = 0;
    bool runnable = false;
    if (!QueryThread(f.port, &cpu, &runnable)) {
      return false;
    }
    const uint64_t epoch = f.wake_epoch.load(std::memory_order_acquire);
    if (!runnable) {
      // Blocked or sleeping on the host (e.g. file I/O or mutex outside GuestWaitScope), not
      // CPU-preempted by the audio worker: holding here cannot advance a sleeping thread and
      // would starve the audio ring.
      f.observed_wake_epoch.store(epoch, std::memory_order_relaxed);
      f.last_cpu_us.store(cpu, std::memory_order_relaxed);
      return false;
    }
    if (!af.initialized) {
      af.initialized = true;
      af.start_epoch = epoch;
      af.start_cpu = cpu;
      const uint64_t prev_epoch = f.observed_wake_epoch.load(std::memory_order_relaxed);
      f.observed_wake_epoch.store(epoch, std::memory_order_relaxed);
      f.last_cpu_us.store(cpu, std::memory_order_relaxed);
      if (epoch == prev_epoch) {
        // Already observed runnable in this same wake epoch (continuously running thread): do not
        // hold again, since XNU thread_basic_info user_time can lag 5-10 ms on an actively running
        // core even when the thread is making full CPU progress.
        return false;
      }
      // Newly woken since our last check: hold briefly so a preempted feeder finishes its hand-off.
      return true;
    }
    f.observed_wake_epoch.store(epoch, std::memory_order_relaxed);
    f.last_cpu_us.store(cpu, std::memory_order_relaxed);
    if (epoch != af.start_epoch || cpu > af.start_cpu) {
      // Feeder reached GuestWaitScope (new wake epoch) or made CPU progress: not preempted.
      return false;
    }
    return true;
  };

  bool waited = false;
  for (;;) {
    uint32_t stalled = 0;
    for (size_t i = 0; i < stack_count; ++i) {
      if (check_feeder(stack_feeders[i])) {
        ++stalled;
      }
    }
    for (auto& f : overflow_feeders) {
      if (check_feeder(f)) {
        ++stalled;
      }
    }
    result.stalled = stalled;
    if (stalled == 0) {
      break;
    }
    if (should_stop && should_stop(stop_ctx)) {
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      result.expired = true;
      break;
    }
    waited = true;
    // Give up the core briefly so a descheduled runnable feeder can complete its hand-off store.
    // Use a NOTE_CRITICAL kqueue timer so background QoS / App Nap cannot coalesce 40 us to 50 ms.
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1);
    t_strict_timer.SleepUs(40);
  }
  if (waited) {
    result.held_us = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
  }
#else
  (void)cap_us;
  (void)should_stop;
  (void)stop_ctx;
#endif
  return result;
}

}  // namespace rex::thread
