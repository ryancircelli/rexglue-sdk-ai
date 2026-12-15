/**
 * @file        base/threading_posix.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/platform/socket.h>
#include <rex/platform.h>
#include <rex/platform/exception_handler.h>
#include <rex/platform/code_scope.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>

static_assert(REX_PLATFORM_LINUX || REX_PLATFORM_MAC, "This file is POSIX-only");

#include <signal.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <poll.h>
#include <pthread.h>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread/qos.h>
#include <sys/event.h>
#endif
#include <semaphore.h>

#include <fcntl.h>
#if defined(__APPLE__)
#include <cstdio>

#include <mach/mach.h>
#else
#include <sys/eventfd.h>
#endif
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/chrono.h>
#include <rex/math.h>
#include <rex/platform/timer.h>
#include <rex/thread_audio.h>

#include "base/signal_context.h"

#include <sched.h>

#if REX_PLATFORM_ANDROID
#include <dlfcn.h>

#include <rex/main_android.h>
#include <rex/utility.h>
#endif

#if REX_PLATFORM_MAC
static_assert(rex::platform::detail::kRedirectFrameFP == 0x00 &&
              rex::platform::detail::kRedirectFrameLR == 0x08 &&
              rex::platform::detail::kRedirectFrameSP == 0x10 &&
              rex::platform::detail::kRedirectFramePC == 0x18 &&
              rex::platform::detail::kRedirectFrameTarget == 0x20);
#if REX_ARCH_AMD64
__asm__(
    ".text\n"
    ".globl _rex_redirect_trampoline\n"
    ".private_extern _rex_redirect_trampoline\n"
    ".p2align 4\n"
    "_rex_redirect_trampoline:\n"
    ".cfi_startproc\n"
    ".cfi_signal_frame\n"
    ".cfi_escape 0x0f, 0x03, 0x77, 0x10, 0x06\n"
    ".cfi_escape 0x10, 0x06, 0x02, 0x77, 0x00\n"
    ".cfi_escape 0x10, 0x10, 0x02, 0x77, 0x18\n"
    "  call *0x20(%rsp)\n"
    "  ud2\n"
    ".cfi_endproc\n");
#else
__asm__(
    ".text\n"
    ".globl _rex_redirect_trampoline\n"
    ".private_extern _rex_redirect_trampoline\n"
    ".p2align 2\n"
    "_rex_redirect_trampoline:\n"
    ".cfi_startproc\n"
    ".cfi_signal_frame\n"
    ".cfi_return_column 32\n"
    ".cfi_escape 0x0f, 0x03, 0x8f, 0x10, 0x06\n"
    ".cfi_escape 0x10, 0x1d, 0x02, 0x8f, 0x00\n"
    ".cfi_escape 0x10, 0x1e, 0x02, 0x8f, 0x08\n"
    ".cfi_escape 0x10, 0x20, 0x02, 0x8f, 0x18\n"
    "  ldr x16, [sp, #0x20]\n"
    "  blr x16\n"
    "  brk #1\n"
    ".cfi_endproc\n");
#endif
#endif

namespace rex::platform {

#if REX_PLATFORM_ANDROID
static void* g_android_libc;
// Android API 26 and later.
static int (*g_android_pthread_getname_np)(pthread_t pthread, char* buf, size_t n);

void AndroidInitialize() {
  if (rex::GetAndroidAPILevel() >= 26) {
    g_android_libc = dlopen("libc.so", RTLD_NOW);
    REX_ASSERT(g_android_libc != nullptr);
    if (g_android_libc) {
      g_android_pthread_getname_np = reinterpret_cast<decltype(g_android_pthread_getname_np)>(
          dlsym(g_android_libc, "pthread_getname_np"));
      REX_ASSERT(g_android_pthread_getname_np != nullptr);
    }
  }
}

void AndroidShutdown() {
  g_android_pthread_getname_np = nullptr;
  if (g_android_libc) {
    dlclose(g_android_libc);
    g_android_libc = nullptr;
  }
}
#endif

template <typename Rep, typename Period>
inline timespec DurationToTimeSpec(std::chrono::duration<Rep, Period> duration) {
  auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(duration);
  auto div = ldiv(nanoseconds.count(), 1000000000L);
  return timespec{div.quot, div.rem};
}

/** Signals that interrupt a thread, mapped onto SIGRTMIN through SIGRTMAX. */
enum class SignalType : u8 { kThreadSuspend, kThreadUserCallback, kCount };

int GetSystemSignal(SignalType num) {
#if defined(__APPLE__)
  // macOS has no realtime signals (SIGRTMIN..SIGRTMAX), so the two user defined signals are used.
  switch (num) {
    case SignalType::kThreadSuspend:
      return SIGUSR1;
    case SignalType::kThreadUserCallback:
      return SIGUSR2;
    default:
      REX_UNHANDLED_CASE(num);
      return SIGUSR1;
  }
#else
  auto result = SIGRTMIN + static_cast<int>(num);
  REX_ASSERT(result < SIGRTMAX);
  return result;
#endif
}

/** A mutex whose holder takes no thread suspend signal until it unlocks. */
class SuspendSafeMutex {
 public:
  void lock() {
    if (depth++ == 0) {
      sigset_t suspend;
      sigemptyset(&suspend);
      sigaddset(&suspend, GetSystemSignal(SignalType::kThreadSuspend));
      pthread_sigmask(SIG_BLOCK, &suspend, &saved_mask);
    }
    mutex_.lock();
  }

  void unlock() {
    mutex_.unlock();
    if (--depth == 0) {
      pthread_sigmask(SIG_SETMASK, &saved_mask, nullptr);
    }
  }

  template <typename Predicate>
  void Wait(std::condition_variable& signal, Predicate ready) {
    std::unique_lock inner(mutex_, std::adopt_lock);
    signal.wait(inner, ready);
    inner.release();
  }

 private:
  static inline thread_local u32 depth = 0;
  static inline thread_local sigset_t saved_mask;
  std::mutex mutex_;
};

SignalType GetSystemSignalType(int num) {
#if defined(__APPLE__)
  switch (num) {
    case SIGUSR1:
      return SignalType::kThreadSuspend;
    case SIGUSR2:
      return SignalType::kThreadUserCallback;
    default:
      REX_UNHANDLED_CASE(num);
      return SignalType::kThreadSuspend;
  }
#else
  return static_cast<SignalType>(num - SIGRTMIN);
#endif
}

std::array<std::atomic<bool>, static_cast<size_t>(SignalType::kCount)> g_signal_handler_installed =
    {};

static void SignalHandler(int signal, siginfo_t* info, void* context);

// Host code frames (HostCodeScope) open on this thread; a suspend signal arriving while it is nonzero
// is held back in t_park_held. Both are touched by the signal handler, hence volatile.
thread_local volatile u32 t_host_code_depth = 0;
thread_local volatile bool t_park_held = false;

void InstallSignalHandler(SignalType type) {
  bool expected = false;
  if (!g_signal_handler_installed[static_cast<size_t>(type)].compare_exchange_strong(expected,
                                                                                     true)) {
    return;
  }
  struct sigaction action{};
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  action.sa_sigaction = SignalHandler;
  sigemptyset(&action.sa_mask);
  if (sigaction(GetSystemSignal(type), &action, nullptr) != 0) {
    g_signal_handler_installed[static_cast<size_t>(type)] = false;
  }
}

void WidenProcessAffinity() {}

u32 GetCallerSystemThreadID() {
#if defined(__APPLE__)
  return static_cast<u32>(pthread_mach_thread_np(pthread_self()));
#else
  return static_cast<u32>(syscall(SYS_gettid));
#endif
}

void MaybeYield() {
  SpinScope spin;
#if REX_PLATFORM_MAC
  thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
#else
  sched_yield();
#endif
  __sync_synchronize();
}

void SyncMemory() {
  __sync_synchronize();
}

#if REX_PLATFORM_MAC
/**
 * Guest timed sleeps and timed waits on macOS. pthread_cond_timedwait and nanosleep are subject to timer
 * coalescing, so a 1 ms guest sleep can wake several ms late (worse in Low Power Mode or with the window
 * minimized), and a game thread that sleeps in a loop then paces the whole frame. The waiting thread opts out of
 * coalescing once (latency QoS tier 0); short waits then end with a yield loop over the last ~150 us.
 * REX_MAC_PRECISE_SLEEP=0 turns this off.
 */
bool MacPreciseSleepEnabled() {
  static const bool enabled = [] {
    const char* v = std::getenv("REX_MAC_PRECISE_SLEEP");
    return !(v && (v[0] == '0' || v[0] == 'f' || v[0] == 'F' || v[0] == 'n' || v[0] == 'N'));
  }();
  return enabled;
}

void MarkThreadLatencyCritical() {
  thread_local bool latency_set = false;
  if (latency_set) {
    return;
  }
  latency_set = true;
  thread_latency_qos_policy_data_t lq = {LATENCY_QOS_TIER_0};
  thread_policy_set(mach_thread_self(), THREAD_LATENCY_QOS_POLICY, reinterpret_cast<thread_policy_t>(&lq),
                    THREAD_LATENCY_QOS_POLICY_COUNT);
  thread_throughput_qos_policy_data_t tq = {THROUGHPUT_QOS_TIER_0};
  thread_policy_set(mach_thread_self(), THREAD_THROUGHPUT_QOS_POLICY, reinterpret_cast<thread_policy_t>(&tq),
                    THREAD_THROUGHPUT_QOS_POLICY_COUNT);
}

constexpr std::chrono::microseconds kPreciseSpan{150};
constexpr std::chrono::milliseconds kPreciseMax{50};

struct ThreadStrictSleepTimer {
  int kq = -1;

  ~ThreadStrictSleepTimer() {
    if (kq >= 0) {
      close(kq);
      kq = -1;
    }
  }

  bool WaitNs(uint64_t ns) {
    if (kq < 0) {
      kq = kqueue();
    }
    if (kq < 0) {
      return false;
    }
    struct kevent64_s ev{};
    ev.ident = 1;
    ev.filter = EVFILT_TIMER;
    ev.flags = EV_ADD | EV_ONESHOT;
    ev.fflags = NOTE_CRITICAL | NOTE_NSECONDS;
    ev.data = static_cast<int64_t>(ns);
    struct kevent64_s out{};
    const int ret = kevent64(kq, &ev, 1, &out, 1, 0, nullptr);
    return ret >= 0 || errno == EINTR;
  }
};

thread_local ThreadStrictSleepTimer t_strict_sleep_timer;

void PreciseSleepMac(std::chrono::microseconds duration) {
  MarkThreadLatencyCritical();
  static const mach_timebase_info_data_t tb = [] {
    mach_timebase_info_data_t t;
    mach_timebase_info(&t);
    return t;
  }();
  const uint64_t ns = static_cast<uint64_t>(duration.count()) * 1000ull;
  const uint64_t ticks = (ns * tb.denom + tb.numer - 1) / tb.numer;
  const uint64_t deadline = mach_absolute_time() + ticks;
  for (;;) {
    const uint64_t now = mach_absolute_time();
    if (now >= deadline) {
      return;
    }
    const uint64_t remaining_ns = ((deadline - now) * tb.numer + tb.denom - 1) / tb.denom;
    if (!t_strict_sleep_timer.WaitNs(remaining_ns)) {
      mach_wait_until(deadline);
      return;
    }
  }
}
#endif

void SleepFor(std::chrono::microseconds duration) {
  SpinScope spin;  // wait mechanics count as spin in the deterministic bench
#if REX_PLATFORM_MAC
  if (MacPreciseSleepEnabled() && duration.count() > 0 && duration < kPreciseMax) {
    PreciseSleepMac(duration);
    return;
  }
#endif
  timespec rqtp = DurationToTimeSpec(duration);
  timespec rmtp = {};
  auto p_rqtp = &rqtp;
  auto p_rmtp = &rmtp;
  int ret = 0;
  do {
    ret = nanosleep(p_rqtp, p_rmtp);
    std::swap(p_rqtp, p_rmtp);
  } while (ret == -1 && errno == EINTR);
}

std::chrono::milliseconds GetCurrentThreadCPUTime() {
#if REX_PLATFORM_MAC
  thread_basic_info_data_t info{};
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  if (thread_info(pthread_mach_thread_np(pthread_self()), THREAD_BASIC_INFO,
                  reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) {
    return {};
  }
  return std::chrono::seconds(info.user_time.seconds + info.system_time.seconds) +
         std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::microseconds(
             info.user_time.microseconds + info.system_time.microseconds));
#else
  timespec now{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
  return std::chrono::seconds(now.tv_sec) + std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::nanoseconds(now.tv_nsec));
#endif
}

using Deadline = std::chrono::steady_clock::time_point;

/** A deadline that has already passed, so a poll (timeout 0) never reads the clock. */
constexpr Deadline kPollDeadline = Deadline::min();

/** Converts a timeout to a deadline, with max() meaning none. */
Deadline MakeDeadline(std::chrono::milliseconds timeout) {
  if (timeout == std::chrono::milliseconds::max()) {
    return Deadline::max();
  }
  if (timeout <= std::chrono::milliseconds::zero()) {
    return kPollDeadline;
  }
  return std::chrono::steady_clock::now() + timeout;
}

bool DeadlinePassed(Deadline deadline) {
  if (deadline == Deadline::max()) {
    return false;
  }
  return deadline == kPollDeadline || std::chrono::steady_clock::now() >= deadline;
}

class PosixConditionBase;

/** Blocks one thread until an object it waits on changes or a user callback arrives. */
class Waiter {
 public:
  /**
   * Starts a wait. A grantable wait (one object, or wait any) can be ended by an object handing its
   * signal straight to this thread (TryGrant), as the Xbox 360 kernel releases a queued waiter.
   */
  void Open(bool grantable) {
    std::lock_guard<std::mutex> lock(mutex_);
    grantable_ = grantable;
    grant_ = nullptr;
  }

  /** Ends the wait: no more grants. Returns the object that granted one, if any. */
  PosixConditionBase* Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    grantable_ = false;
    return std::exchange(grant_, nullptr);
  }

  /** Like Close, but only when a grant arrived; otherwise the wait stays open. */
  PosixConditionBase* TakeGrant() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (grant_) {
      grantable_ = false;
    }
    return std::exchange(grant_, nullptr);
  }

  /** Hands a signal to this waiter. Called with the granting object's mutex held. */
  bool TryGrant(PosixConditionBase* from) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!grantable_ || grant_) {
      return false;
    }
    grant_ = from;
    ++sequence_;
    changed_.notify_all();
    return true;
  }

  /**
   * Ends the wait of a thread that will never run again, so objects hand their signals to the next
   * waiter. A grant it already holds is dropped. False when its lock is held (the thread was
   * stopped inside a grant), which leaves the wait as it was.
   */
  bool TryRefuse() {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) {
      return false;
    }
    grantable_ = false;
    grant_ = nullptr;
    return true;
  }

  void Wake() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++sequence_;
    changed_.notify_all();
  }

  u64 GetSequence() {
    std::lock_guard<std::mutex> lock(mutex_);
    return sequence_;
  }

  /**
   * Blocks until the change count differs from seen or the deadline passes.
   *
   * @param seen The count read before the state check.
   * @param deadline When to give up, or time_point::max() to wait forever.
   */
  void WaitChange(u64 seen, Deadline deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    const auto changed = [&] { return sequence_ != seen; };
    if (deadline == Deadline::max()) {
      changed_.wait(lock, changed);
      return;
    }
#if REX_PLATFORM_MAC
    if (MacPreciseSleepEnabled()) {
      const auto now = std::chrono::steady_clock::now();
      if (deadline - now < kPreciseMax) {
        MarkThreadLatencyCritical();
        // Wait on the condition until shortly before the deadline, then yield-spin the rest so the wake is not
        // delayed by timer coalescing.
        if (deadline - now > kPreciseSpan) {
          changed_.wait_until(lock, deadline - kPreciseSpan, changed);
        }
        while (!changed() && std::chrono::steady_clock::now() < deadline) {
          lock.unlock();
          sched_yield();
          lock.lock();
        }
        return;
      }
    }
#endif
    changed_.wait_until(lock, deadline, changed);
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  u64 sequence_ = 0; /**< Protected by mutex_. */
  bool grantable_ = false;               /**< Protected by mutex_. */
  PosixConditionBase* grant_ = nullptr;  /**< Protected by mutex_. */
};

Waiter& CurrentWaiter(bool alertable);
thread_local bool g_alertable_state = false;
bool DispatchCurrentThreadUserCallback();
SleepResult AlertableSleep(std::chrono::microseconds duration) {
  g_alertable_state = true;
  const auto deadline = std::chrono::steady_clock::now() + duration;
  Waiter& waiter = CurrentWaiter(true);
  while (true) {
    const u64 seen = waiter.GetSequence();
    if (DispatchCurrentThreadUserCallback()) {
      g_alertable_state = false;
      return SleepResult::kAlerted;
    }
    if (DeadlinePassed(deadline)) {
      g_alertable_state = false;
      return SleepResult::kSuccess;
    }
    waiter.WaitChange(seen, deadline);
  }
}

TLSHandle AllocateTLSHandle() {
  auto key = static_cast<pthread_key_t>(-1);
  auto res = pthread_key_create(&key, nullptr);
  REX_ASSERT(res == 0);
  REX_ASSERT(key != static_cast<pthread_key_t>(-1));
  return static_cast<TLSHandle>(key);
}

bool FreeTLSHandle(TLSHandle handle) {
  return pthread_key_delete(static_cast<pthread_key_t>(handle)) == 0;
}

uintptr_t GetTLSValue(TLSHandle handle) {
  return reinterpret_cast<uintptr_t>(pthread_getspecific(static_cast<pthread_key_t>(handle)));
}

bool SetTLSValue(TLSHandle handle, uintptr_t value) {
  // NOLINTNEXTLINE(performance-no-int-to-ptr): pthread passes the value as a void pointer
  return pthread_setspecific(static_cast<pthread_key_t>(handle), reinterpret_cast<void*>(value)) ==
         0;
}

#if defined(__APPLE__)
/**
 * Emulates an unnamed semaphore, since sem_init fails with ENOSYS on macOS. sem_wait and sem_post
 * stay async signal safe, which WaitSuspended() needs.
 *
 * @return The semaphore, or SEM_FAILED.
 */
static sem_t* CreateAnonymousSemaphore() {
  static std::atomic<u64> counter{0};
  char name[64];
  std::snprintf(name, sizeof(name), "/rexsusp_%d_%llu", static_cast<int>(getpid()),
                static_cast<unsigned long long>(counter.fetch_add(1, std::memory_order_relaxed)));
  sem_t* sem = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
  if (sem != SEM_FAILED) {
    sem_unlink(name);
  }
  return sem;
}
#endif  // __APPLE__

bool CurrentThreadHasUserCallback();

class PosixConditionBase;

/** Registers a waiter on a set of objects for the lifetime of the scope. */
class WaitRegistration : public NonCopyable {
 public:
  /** @param conditions The objects, which must stay alive and unchanged until Release. */
  WaitRegistration(Waiter& waiter, std::span<PosixConditionBase* const> conditions);
  ~WaitRegistration() { Release(); }

  /** Removes the waiter from every object. Safe to call again. */
  void Release();

 private:
  Waiter& waiter_;
  std::span<PosixConditionBase* const> conditions_;
};

/** Holds up to N pointers on the stack and spills to the heap only past that. */
template <size_t N>
class PointerList {
 public:
  explicit PointerList(size_t size) {
    if (size > N) {
      heap_.resize(size);
    }
    size_ = size;
  }
  PosixConditionBase** data() { return heap_.empty() ? inline_.data() : heap_.data(); }
  size_t size() const { return size_; }
  void resize(size_t size) { size_ = size; }
  std::span<PosixConditionBase*> span() { return {data(), size_}; }

 private:
  std::array<PosixConditionBase*, N> inline_;
  std::vector<PosixConditionBase*> heap_;
  size_t size_;
};

/** Waits of up to this many objects need no heap allocation. */
constexpr size_t kInlineWaitObjects = 16;

class PosixConditionBase {
 public:
  PosixConditionBase() {
#if REX_PLATFORM_LINUX
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) == 0) {
      if (pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) == 0) {
        auto native_mutex = static_cast<pthread_mutex_t*>(mutex_.native_handle());
        pthread_mutex_destroy(native_mutex);
        pthread_mutex_init(native_mutex, &attr);
      }
      pthread_mutexattr_destroy(&attr);
    }
#endif
  }

  virtual ~PosixConditionBase() = default;
  virtual bool Signal() = 0;

  /**
   * True when a wait on this object alone would succeed right now without changing its state, so
   * it can be answered without taking the lock. False when unsure.
   */
  virtual bool IsSignaledWithoutConsuming() const { return false; }

  /**
   * Blocks until the objects satisfy the wait, the deadline passes or, for an alertable wait, a
   * user callback arrives.
   *
   * @param handles The objects to wait on.
   * @param wait_all True to need every object, false to need one.
   * @param alertable True to let a queued user callback end the wait.
   * @param deadline When the wait times out, or time_point::max() to wait forever.
   * @return Why the wait ended and the index of the object for a success or an abandon.
   */
  static std::pair<WaitResult, size_t> WaitMultiple(std::span<PosixConditionBase* const> handles,
                                                    bool wait_all, bool alertable,
                                                    Deadline deadline,
                                                    PosixConditionBase* to_signal = nullptr) {
    REX_ASSERT(!handles.empty());
    // Lock in address order so two waits on overlapping sets cannot deadlock.
    PointerList<kInlineWaitObjects> order_storage(handles.size());
    std::ranges::copy(handles, order_storage.data());
    if (handles.size() > 1) {
      auto sorted = order_storage.span();
      std::ranges::sort(sorted, std::less<>{});
      order_storage.resize(size_t(std::ranges::unique(sorted).begin() - sorted.begin()));
    }
    const std::span<PosixConditionBase* const> order = order_storage.span();
    // A wait that can finish now needs no queueing: no grant can reach it, and it skips the waiter
    // and per-object registration. A pending user callback must still win, so leave that to the
    // slow path.
    if (!to_signal && !(alertable && CurrentThreadHasUserCallback())) {
      if (handles.size() == 1 && handles[0]->IsSignaledWithoutConsuming()) {
        return std::make_pair(WaitResult::kSuccess, size_t{0});
      }
      if (auto result = TryComplete(handles, order, wait_all, nullptr)) {
        return *result;
      }
      if (DeadlinePassed(deadline)) {
        return std::make_pair(WaitResult::kTimeout, size_t{0});
      }
    }
    Waiter& waiter = CurrentWaiter(alertable);
    waiter.Open(!wait_all || order.size() == 1);
    WaitRegistration registration(waiter, order);
    const auto granted = [&](PosixConditionBase* from) {
      return std::make_pair(WaitResult::kSuccess,
                            size_t(std::ranges::find(handles, from) - handles.begin()));
    };
    // SignalAndWait signals only once this thread is queued, with no lock held, so a thread it wakes
    // that signals back cannot have that signal taken by a later arrival.
    if (to_signal && !to_signal->Signal()) {
      if (PosixConditionBase* from = waiter.Close()) {
        registration.Release();
        from->ReturnGrant();
      }
      return std::make_pair(WaitResult::kFailed, size_t{0});
    }
    while (true) {
      const u64 seen = waiter.GetSequence();
      if (alertable && CurrentThreadHasUserCallback()) {
        if (PosixConditionBase* from = waiter.Close()) {
          return granted(from);  // the callback stays queued for the next alertable wait
        }
        registration.Release();
        DispatchCurrentThreadUserCallback();
        return std::make_pair(WaitResult::kUserCallback, size_t{0});
      }
      if (auto result = TryComplete(handles, order, wait_all, &waiter)) {
        return *result;
      }
      if (DeadlinePassed(deadline)) {
        if (PosixConditionBase* from = waiter.Close()) {
          return granted(from);
        }
        return std::make_pair(WaitResult::kTimeout, size_t{0});
      }
      waiter.WaitChange(seen, deadline);
    }
  }

  /**
   * Adds a waiter that every state change of this object wakes.
   *
   * @param waiter The waiter, which must stay alive until Unregister.
   */
  void Register(Waiter& waiter) {
    std::lock_guard<std::mutex> lock(mutex_);
    waiters_.push_back(&waiter);
  }

  void Unregister(Waiter& waiter) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = std::ranges::find(waiters_, &waiter); it != waiters_.end()) {
      waiters_.erase(it);
    }
  }

  virtual void* GetNativeHandle() const {
    return const_cast<std::condition_variable&>(cond_).native_handle();
  }

 protected:
  inline virtual bool GetSignaled() const = 0;
  inline virtual void PostExecution() = 0;
  virtual bool TakeAbandoned() { return false; }

 public:
  /** A grant came back unused (SignalAndWait's signal failed): pass it on. Takes mutex_. */
  virtual void ReturnGrant() {}

 protected:
  /** Hands the signal to the registered waiter that has waited longest. Callers hold mutex_. */
  bool GrantOldest() {
    return std::ranges::any_of(waiters_, [this](Waiter* waiter) { return waiter->TryGrant(this); });
  }

  /** Hands the signal to every registered waiter that can take one. Callers hold mutex_. */
  void GrantAll() {
    for (Waiter* waiter : waiters_) {
      waiter->TryGrant(this);
    }
  }

  /** Wakes everything blocked on this object. Callers hold mutex_. */
  void NotifyWaiters() {
    for (Waiter* waiter : waiters_) {
      waiter->Wake();
    }
  }

  std::condition_variable cond_;
  std::mutex mutex_;
  std::vector<Waiter*> waiters_; /**< Protected by mutex_. */

 private:
  bool Lock() {
#if REX_PLATFORM_LINUX
    auto native_mutex = static_cast<pthread_mutex_t*>(mutex_.native_handle());
    const int result = pthread_mutex_lock(native_mutex);
    if (result == EOWNERDEAD) {
      pthread_mutex_consistent(native_mutex);
      return true;
    }
    return result == 0;
#else
    mutex_.lock();
    return true;
#endif
  }

  void Unlock() { mutex_.unlock(); }

  static std::optional<std::pair<WaitResult, size_t>> TryComplete(
      std::span<PosixConditionBase* const> handles, std::span<PosixConditionBase* const> order,
      bool wait_all, Waiter* waiter) {
    size_t locked = 0;
    const auto unlock = [&] {
      while (locked > 0) {
        order[--locked]->Unlock();
      }
    };
    for (PosixConditionBase* handle : order) {
      if (!handle->Lock()) {
        unlock();
        return std::make_pair(WaitResult::kFailed, size_t{0});
      }
      ++locked;
    }
    // With every object locked no grant can arrive: take one that did, or close once this wait
    // consumes, so no object hands a second signal to it.
    if (PosixConditionBase* from = waiter ? waiter->TakeGrant() : nullptr) {
      unlock();
      return std::make_pair(WaitResult::kSuccess,
                            size_t(std::ranges::find(handles, from) - handles.begin()));
    }
    size_t first_signaled = std::numeric_limits<size_t>::max();
    bool condition_met = false;
    if (wait_all) {
      condition_met = std::ranges::all_of(handles, &PosixConditionBase::GetSignaled);
      first_signaled = 0;
    } else {
      for (size_t i = 0; i < handles.size(); ++i) {
        if (handles[i]->GetSignaled()) {
          first_signaled = i;
          condition_met = true;
          break;
        }
      }
    }
    if (!condition_met) {
      unlock();
      return std::nullopt;
    }
    if (waiter) {
      waiter->Close();
    }
    size_t first_abandoned = std::numeric_limits<size_t>::max();
    if (wait_all) {
      for (size_t i = 0; i < handles.size(); ++i) {
        handles[i]->PostExecution();
        if (handles[i]->TakeAbandoned() && first_abandoned == std::numeric_limits<size_t>::max()) {
          first_abandoned = i;
        }
      }
    } else {
      handles[first_signaled]->PostExecution();
      if (handles[first_signaled]->TakeAbandoned()) {
        first_abandoned = first_signaled;
      }
    }
    unlock();
    if (first_abandoned != std::numeric_limits<size_t>::max()) {
      return std::make_pair(WaitResult::kAbandoned, first_abandoned);
    }
    return std::make_pair(WaitResult::kSuccess, first_signaled);
  }
};

/** Wait and signal object built on a mutex and condition variable. */
template <typename T>
class PosixCondition {};

template <>
class PosixCondition<Event> : public PosixConditionBase {
 public:
  PosixCondition(bool manual_reset, bool initial_state)
      : signal_(initial_state), manual_reset_(manual_reset) {}
  ~PosixCondition() override {
    if (poll_read_ != -1) {
      close(poll_read_);
    }
    if (poll_write_ != -1 && poll_write_ != poll_read_) {
      close(poll_write_);
    }
  }

  /**
   * Sets the event. A manual-reset event releases every thread waiting now (they succeed even if
   * the event is reset before they run) and stays set. An auto-reset event hands the signal to the
   * thread that has waited longest and stays clear; with nobody waiting it stays set.
   */
  bool Signal() override {
    auto lock = std::unique_lock<std::mutex>(mutex_);
    SetLocked();
    NotifyWaiters();
    return true;
  }

  /** Releases the threads waiting now (one for an auto-reset event) and leaves the event clear. */
  void Pulse() {
    auto lock = std::unique_lock<std::mutex>(mutex_);
    if (manual_reset_) {
      GrantAll();
    } else {
      GrantOldest();
    }
    Lower();
    NotifyWaiters();
  }

  void ReturnGrant() override {
    auto lock = std::unique_lock<std::mutex>(mutex_);
    if (!manual_reset_) {
      SetLocked();
      NotifyWaiters();
    }
  }

  void Reset() {
    // Clearing a clear event changes nothing, so it needs no lock.
    if (!signal_.load(std::memory_order_acquire)) {
      return;
    }
    auto lock = std::unique_lock<std::mutex>(mutex_);
    Lower();
  }

  /** A manual-reset event stays set through a wait, so a set one can be read without the lock. */
  bool IsSignaledWithoutConsuming() const override {
    return manual_reset_ && signal_.load(std::memory_order_acquire);
  }

  /**
   * Returns a descriptor that polls readable while the event is set, creating it on first use, or
   * -1 when it cannot be created.
   */
  int GetPollFD() {
    auto lock = std::unique_lock<std::mutex>(mutex_);
    if (poll_read_ != -1) {
      return poll_read_;
    }
#if defined(__APPLE__)
    int ends[2];
    if (pipe(ends) != 0) {
      return -1;
    }
    for (const int end : ends) {
      const int flags = fcntl(end, F_GETFL);
      if (flags == -1 || fcntl(end, F_SETFL, flags | O_NONBLOCK) == -1 ||
          fcntl(end, F_SETFD, FD_CLOEXEC) == -1) {
        close(ends[0]);
        close(ends[1]);
        return -1;
      }
    }
    poll_read_ = ends[0];
    poll_write_ = ends[1];
#else
    poll_read_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    poll_write_ = poll_read_;
    if (poll_read_ == -1) {
      return -1;
    }
#endif
    if (GetSignaled()) {
      Post();
    }
    return poll_read_;
  }

 private:
  bool GetSignaled() const override { return signal_.load(std::memory_order_relaxed); }
  void PostExecution() override {
    if (!manual_reset_) {
      Lower();
    }
  }
  void SetLocked() {
    if (manual_reset_) {
      Raise();
      GrantAll();
    } else if (!GetSignaled() && !GrantOldest()) {
      Raise();
    }
  }
  void Raise() {
    if (!GetSignaled()) {
      signal_.store(true, std::memory_order_release);
      Post();
    }
  }
  void Lower() {
    if (GetSignaled()) {
      signal_.store(false, std::memory_order_relaxed);
      if (poll_read_ != -1) {
        u64 count;
        [[maybe_unused]] const ssize_t drained = read(poll_read_, &count, sizeof(count));
      }
    }
  }
  void Post() const {
    if (poll_write_ != -1) {
      const u64 one = 1;
      [[maybe_unused]] const ssize_t posted = write(poll_write_, &one, sizeof(one));
    }
  }
  std::atomic<bool> signal_;  /**< Written under mutex_; IsSignaledWithoutConsuming reads it bare. */
  const bool manual_reset_;
  int poll_read_ = -1;
  int poll_write_ = -1;
};

template <>
class PosixCondition<Semaphore> : public PosixConditionBase {
 public:
  PosixCondition(int initial_count, int maximum_count)
      : count_(initial_count), maximum_count_(maximum_count) {}

  bool Signal() override { return Release(1, nullptr); }

  int GetCount() {
    std::lock_guard lock(mutex_);
    return count_;
  }

  bool Release(int release_count, int* out_previous_count) {
    auto lock = std::unique_lock<std::mutex>(mutex_);
    if (release_count > maximum_count_ - count_) {
      return false;
    }
    if (out_previous_count) {
      *out_previous_count = count_;
    }
    count_ += release_count;
    NotifyWaiters();
    return true;
  }

 private:
  bool GetSignaled() const override { return count_ > 0; }
  void PostExecution() override {
    count_--;
    NotifyWaiters();
  }
  int count_;
  const int maximum_count_;
};

namespace {
void ArmMutantAbandonOnExit();
}  // namespace

template <>
class PosixCondition<Mutant> : public PosixConditionBase {
 public:
  explicit PosixCondition(bool initial_owner) {
    if (initial_owner) {
      count_ = 1;
      owner_ = pthread_self();
      ArmMutantAbandonOnExit();
    }
    auto& registry = Registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.mutants.push_back(this);
  }

  ~PosixCondition() override {
    auto& registry = Registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    std::erase(registry.mutants, this);
  }

  bool Signal() override { return Release(); }

  bool Release() {
    auto lock = std::unique_lock<std::mutex>(mutex_);
    if (count_ == 0 || !pthread_equal(owner_, pthread_self())) {
      return false;
    }
    --count_;
    if (count_ == 0) {
      NotifyWaiters();
    }
    return true;
  }

  static void AbandonOwnedBy(pthread_t thread) {
    auto& registry = Registry();
    std::lock_guard<std::mutex> registry_lock(registry.mutex);
    for (PosixCondition* mutant : registry.mutants) {
      auto lock = std::unique_lock<std::mutex>(mutant->mutex_);
      if (mutant->count_ == 0 || !pthread_equal(mutant->owner_, thread)) {
        continue;
      }
      mutant->count_ = 0;
      mutant->abandoned_ = true;
      mutant->NotifyWaiters();
    }
  }

  void* GetNativeHandle() const override { return const_cast<std::mutex&>(mutex_).native_handle(); }

 private:
  struct MutantRegistry {
    std::mutex mutex;
    std::vector<PosixCondition*> mutants;
  };

  static MutantRegistry& Registry() {
    // Process-lifetime allocation avoids static-destruction ordering races when
    // thread_local MutantExitGuard runs AbandonOwnedBy during teardown.
    static MutantRegistry* registry = new MutantRegistry();
    return *registry;
  }

  bool GetSignaled() const override { return count_ == 0 || pthread_equal(owner_, pthread_self()); }
  void PostExecution() override {
    count_++;
    owner_ = pthread_self();
    ArmMutantAbandonOnExit();
  }
  bool TakeAbandoned() override { return std::exchange(abandoned_, false); }
  u32 count_ = 0;
  pthread_t owner_{};
  bool abandoned_ = false;
};

namespace {

struct MutantExitGuard {
  bool armed = false;
  ~MutantExitGuard() {
    if (armed) {
      PosixCondition<Mutant>::AbandonOwnedBy(pthread_self());
    }
  }
};

thread_local MutantExitGuard t_mutant_exit_guard;

void ArmMutantAbandonOnExit() {
  t_mutant_exit_guard.armed = true;
}

}  // namespace

template <>
class PosixCondition<Timer> : public PosixConditionBase {
 public:
  explicit PosixCondition(bool manual_reset)
      : callback_(nullptr), signal_(false), manual_reset_(manual_reset) {}

  virtual ~PosixCondition() { Cancel(); }

  bool Signal() override {
    std::lock_guard<std::mutex> lock(mutex_);
    signal_ = true;
    NotifyWaiters();
    return true;
  }

  void SetOnce(std::chrono::steady_clock::time_point due_time, std::function<void()> opt_callback) {
    Cancel();

    std::lock_guard<std::mutex> lock(mutex_);

    callback_ = std::move(opt_callback);
    signal_ = false;
    wait_item_ = QueueTimerOnce(&CompletionRoutine, this, due_time);
  }

  void SetRepeating(std::chrono::steady_clock::time_point due_time,
                    std::chrono::milliseconds period, std::function<void()> opt_callback) {
    Cancel();

    std::lock_guard<std::mutex> lock(mutex_);

    callback_ = std::move(opt_callback);
    signal_ = false;
    wait_item_ = QueueTimerRecurring(&CompletionRoutine, this, due_time, period);
  }

  void Cancel() {
    if (auto wait_item = wait_item_.lock()) {
      wait_item->Disarm();
    }
  }

  void Reset() {
    Cancel();
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = nullptr;
    signal_ = false;
  }

  void* GetNativeHandle() const override {
    REX_ASSERT_ALWAYS();
    return nullptr;
  }

 private:
  static void CompletionRoutine(void* userdata) {
    REX_ASSERT(userdata != nullptr);
    auto timer = reinterpret_cast<PosixCondition<Timer>*>(userdata);
    timer->Signal();
    std::function<void()> callback;
    {
      std::lock_guard<std::mutex> lock(timer->mutex_);
      callback = timer->callback_;
    }
    if (callback) {
      callback();
    }
  }

  bool GetSignaled() const override { return signal_; }
  void PostExecution() override {
    if (!manual_reset_) {
      signal_ = false;
    }
  }
  std::weak_ptr<TimerQueueWaitItem> wait_item_;
  std::function<void()> callback_;
  bool signal_; /**< Protected by mutex_. */
  const bool manual_reset_;
};

namespace {

void ApplyThreadPriority(pthread_t thread, int new_priority) {
#if defined(__APPLE__)
  // pthread_setschedparam permanently opts a thread out of QoS (qos.h), undoing the
  // user-interactive class set at thread start, so macOS could park it on efficiency cores.
  // Xbox priorities are not even in Darwin's SCHED_FIFO range; keep the QoS class instead.
  (void)thread;
  (void)new_priority;
  return;
#endif
  sched_param param{};
  param.sched_priority = new_priority;
  int result = pthread_setschedparam(thread, SCHED_FIFO, &param);
  if (result != 0) {
    switch (result) {
      case EPERM:
        REXSYS_WARN("SetPriority: permission denied");
        break;
      case EINVAL:
        REX_ASSERT_ALWAYS();
        break;
      default:
        REXSYS_WARN("SetPriority: pthread_setschedparam failed ({})", result);
        break;
    }
  }
}

}  // namespace

struct ThreadStartData {
  rex::MoveOnlyFunction<void()> start_routine;
  bool create_suspended;
  Thread* thread_obj;
};

template <>
class PosixCondition<Thread> : public PosixConditionBase {
  enum class State : u8 {
    kUninitialized,
    kRunning,
    kSuspended,
    kFinished,
  };

 public:
  PosixCondition()
      : thread_(0),
        signaled_(false),
        exit_code_(0),
        state_(State::kUninitialized),
        suspend_count_(0) {
#if defined(__APPLE__)
    suspend_sem_ = CreateAnonymousSemaphore();
#else
    sem_init(&suspend_sem_, 0, 0);
#endif
#if REX_PLATFORM_ANDROID
    android_pre_api_26_name_[0] = '\0';
#endif
  }
  bool Initialize(Thread::CreationParameters params, std::unique_ptr<ThreadStartData> start_data) {
    start_data->create_suspended = params.create_suspended;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0)
      return false;
    if (pthread_attr_setstacksize(&attr, params.stack_size) != 0) {
      pthread_attr_destroy(&attr);
      return false;
    }
    if (params.initial_priority != 0) {
      sched_param sched{};
      sched.sched_priority = params.initial_priority + 1;
      if (pthread_attr_setschedpolicy(&attr, SCHED_FIFO) != 0) {
        pthread_attr_destroy(&attr);
        return false;
      }
      if (pthread_attr_setschedparam(&attr, &sched) != 0) {
        pthread_attr_destroy(&attr);
        return false;
      }
    }
    ThreadStartData* const start = start_data.release();
    detail::AddThread();
    if (pthread_create(&thread_, &attr, ThreadStartRoutine, start) != 0) {
      detail::RemoveThread();
      start_data.reset(start);
      pthread_attr_destroy(&attr);
      return false;
    }
    owns_thread_ = true;
    pthread_attr_destroy(&attr);
    return true;
  }

  explicit PosixCondition(pthread_t thread)
      : thread_(thread),
        signaled_(false),
        exit_code_(0),
        state_(State::kRunning),
        suspend_count_(0) {
#if defined(__APPLE__)
    suspend_sem_ = CreateAnonymousSemaphore();
#else
    sem_init(&suspend_sem_, 0, 0);
#endif
#if REX_PLATFORM_ANDROID
    android_pre_api_26_name_[0] = '\0';
#endif
  }

  virtual ~PosixCondition() {
#if defined(__APPLE__)
    if (wake_read_ != -1) {
      close(wake_read_);
      close(wake_write_.load());
    }
#endif
    if (!owns_thread_ || std::exchange(joined_, true)) {
      return;
    }
    if (pthread_equal(thread_, pthread_self())) {
      pthread_detach(thread_);
    } else {
      pthread_join(thread_, nullptr);
    }
  }

  bool Signal() override { return true; }

  std::string GetName() const {
    WaitStarted();
    auto result = std::array<char, 17>{'\0'};
    std::unique_lock lock(state_mutex_);
    if (state_ != State::kUninitialized && state_ != State::kFinished) {
#if REX_PLATFORM_ANDROID
      // Below API 26 pthread_getname_np is absent, so the name is stored in this object.
      if (g_android_pthread_getname_np) {
        if (g_android_pthread_getname_np(thread_, result.data(), result.size() - 1) != 0) {
          REX_ASSERT_ALWAYS();
        }
      } else {
        std::lock_guard<std::mutex> lock(android_pre_api_26_name_mutex_);
        rex::copy_truncating(result.data(), android_pre_api_26_name_, result.size());
      }
#else
      if (pthread_getname_np(thread_, result.data(), result.size() - 1) != 0) {
        REX_ASSERT_ALWAYS();
      }
#endif
    }
    return std::string(result.data());
  }

  void SetName(const std::string& name) {
    WaitStarted();
    std::unique_lock lock(state_mutex_);
    if (state_ != State::kUninitialized && state_ != State::kFinished) {
#if defined(__APPLE__)
      // macOS pthread_setname_np() only names the calling thread.
      if (pthread_equal(thread_, pthread_self())) {
        pthread_setname_np(std::string(name).c_str());
      }
#else
      pthread_setname_np(thread_, std::string(name).c_str());
#endif
#if REX_PLATFORM_ANDROID
      SetAndroidPreAPI26Name(name);
#endif
    }
  }

#if REX_PLATFORM_ANDROID
  void SetAndroidPreAPI26Name(const std::string_view name) {
    if (g_android_pthread_getname_np) {
      return;
    }
    std::lock_guard<std::mutex> lock(android_pre_api_26_name_mutex_);
    rex::copy_truncating(android_pre_api_26_name_, name, rex::CountOf(android_pre_api_26_name_));
  }
#endif

#if defined(__APPLE__)
  u32 GetSystemID() const { return static_cast<u32>(pthread_mach_thread_np(thread_)); }
#else
  u32 GetSystemID() const { return static_cast<u32>(thread_); }
#endif

  u64 GetAffinityMask() const {
    WaitStarted();
#if defined(__APPLE__)
    // macOS has no pthread affinity masks, so every logical processor is reported.
    auto cpu_count = std::min<u32>(GetLogicalProcessorCount(), 64);
    if (cpu_count == 64) {
      return std::numeric_limits<u64>::max();
    }
    return (static_cast<u64>(1) << cpu_count) - 1;
#else
    cpu_set_t cpu_set;
#if REX_PLATFORM_ANDROID
    if (sched_getaffinity(pthread_gettid_np(thread_), sizeof(cpu_set_t), &cpu_set) != 0) {
      REX_ASSERT_ALWAYS();
    }
#else
    if (pthread_getaffinity_np(thread_, sizeof(cpu_set_t), &cpu_set) != 0) {
      REX_ASSERT_ALWAYS();
    }
#endif
    u64 result = 0;
    auto cpu_count = std::min(CPU_SETSIZE, 64);
    for (int i = 0; i < cpu_count; i++) {
      auto set = CPU_ISSET(i, &cpu_set);
      result |= set << i;
    }
    return result;
#endif
  }

  void SetAffinityMask(u64 mask) const {
    WaitStarted();
#if defined(__APPLE__)
    // macOS has no pthread affinity masks, so this does nothing.
    (void)mask;
#else
    cpu_set_t cpu_set;
    CPU_ZERO(&cpu_set);
    for (auto i = 0u; i < 64; i++) {
      if (mask & (1ULL << i)) {
        CPU_SET(i, &cpu_set);
      }
    }
#if REX_PLATFORM_ANDROID
    if (sched_setaffinity(pthread_gettid_np(thread_), sizeof(cpu_set_t), &cpu_set) != 0) {
      REX_ASSERT_ALWAYS();
    }
#else
    if (pthread_setaffinity_np(thread_, sizeof(cpu_set_t), &cpu_set) != 0) {
      REX_ASSERT_ALWAYS();
    }
#endif
#endif
  }

  int GetPriority() const {
    WaitStarted();
    int policy;
    sched_param param{};
    int ret = pthread_getschedparam(thread_, &policy, &param);
    if (ret != 0) {
      return -1;
    }

    return param.sched_priority;
  }

  void SetPriority(int new_priority) const {
    WaitStarted();
    ApplyThreadPriority(thread_, new_priority);
  }

  void QueueUserCallback(rex::MoveOnlyFunction<void()> callback) {
    WaitStarted();
    std::unique_lock lock(state_mutex_);
    if (state_ == State::kFinished) {
      return;
    }
    {
      std::unique_lock<std::mutex> callback_lock(callback_mutex_);
      user_callbacks_.push_back(std::move(callback));
      has_pending_user_callbacks_.store(true);
    }
    waiter_.Wake();
#if defined(__APPLE__)
    SignalWake();
#endif

    // Alertable waits drain the queue on the current thread, so no self signal is sent.
    if (pthread_equal(thread_, pthread_self())) {
      lock.unlock();
      if (g_alertable_state) {
        DispatchQueuedUserCallbacks();
      }
      return;
    }

#if defined(__APPLE__)
    // macOS has no sigqueue, so pthread_kill delivers the signal without the sigval payload.
    int result = pthread_kill(thread_, GetSystemSignal(SignalType::kThreadUserCallback));
#else
    sigval value{};
    value.sival_ptr = this;
#if REX_PLATFORM_ANDROID
    int result = sigqueue(pthread_gettid_np(thread_),
                          GetSystemSignal(SignalType::kThreadUserCallback), value);
#else
    int result = pthread_sigqueue(thread_, GetSystemSignal(SignalType::kThreadUserCallback), value);
#endif
#endif
    lock.unlock();
    if (result != 0) {
      REXSYS_WARN("QueueUserCallback: signal delivery failed ({})", result);
    }
  }

  Waiter& GetWaiter() { return waiter_; }

  bool HasPendingUserCallbacks() const { return has_pending_user_callbacks_.load(); }

#if defined(__APPLE__)
  /**
   * Returns a descriptor that polls readable after a user callback is queued, creating it on first
   * use, or -1 when it cannot be created. Only the owning thread calls this.
   */
  int WakeReadFD() {
    if (wake_read_ != -1) {
      return wake_read_;
    }
    int ends[2];
    if (pipe(ends) != 0) {
      return -1;
    }
    for (const int end : ends) {
      const int flags = fcntl(end, F_GETFL);
      if (flags == -1 || fcntl(end, F_SETFL, flags | O_NONBLOCK) == -1 ||
          fcntl(end, F_SETFD, FD_CLOEXEC) == -1) {
        close(ends[0]);
        close(ends[1]);
        return -1;
      }
    }
    wake_read_ = ends[0];
    wake_write_.store(ends[1]);
    return wake_read_;
  }

  /** Empties the wake descriptor. Only the owning thread calls this. */
  void DrainWake() {
    if (wake_read_ == -1) {
      return;
    }
    char sink[64];
    while (read(wake_read_, sink, sizeof(sink)) > 0) {}
  }
#endif

  bool DispatchQueuedUserCallbacks() {
    if (!has_pending_user_callbacks_.load(std::memory_order_acquire)) {
      return false;
    }

    rex::MoveOnlyFunction<void()> callback;
    {
      std::unique_lock<std::mutex> lock(callback_mutex_);
      if (user_callbacks_.empty()) {
        has_pending_user_callbacks_.store(false, std::memory_order_release);
        return false;
      }
      callback = std::move(user_callbacks_.front());
      user_callbacks_.pop_front();
      has_pending_user_callbacks_.store(!user_callbacks_.empty(), std::memory_order_release);
    }
    if (callback) {
      callback();
    }
    return true;
  }

  bool Resume(u32* out_previous_suspend_count = nullptr) {
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = 0;
    }
    WaitStarted();
    std::unique_lock lock(state_mutex_);
    if (suspend_count_ == 0) {
      return false;
    }
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = suspend_count_;
    }
    --suspend_count_;
    if (suspend_count_ == 0) {
      if (state_ == State::kSuspended) {
        state_ = State::kRunning;
      }
      if (token_owed_) {
        token_owed_ = false;
        // Async signal safe wakeup for WaitSuspended().
        sem_post(GetSuspendSemPtr());
      }
    }
    state_signal_.notify_all();
    return true;
  }

  bool Suspend(u32* out_previous_suspend_count = nullptr) {
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = 0;
    }
    WaitStarted();
    bool is_current_thread = pthread_self() == thread_;
    std::unique_lock lock(state_mutex_);
    if (state_ == State::kFinished) {
      return false;
    }
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = suspend_count_;
    }
    const State prev_state = state_;
    state_ = State::kSuspended;
    const bool already_suspended = suspend_count_++ > 0;
    if (is_current_thread) {
      if (!already_suspended) {
        token_owed_ = true;
        lock.unlock();
        WaitSuspended();
      }
      return true;
    }
    if (already_suspended) {
      return true;
    }
    park_requests_.fetch_add(1, std::memory_order_acq_rel);
    if (pthread_kill(thread_, GetSystemSignal(SignalType::kThreadSuspend)) != 0) {
      park_requests_.fetch_sub(1, std::memory_order_acq_rel);
      --suspend_count_;
      state_ = prev_state;
      return false;
    }
    token_owed_ = true;
    return true;
  }

  bool SuspendIf(Thread::RedirectFilter filter, void* context) {
    WaitStarted();
    if (pthread_equal(thread_, pthread_self())) {
      return false;
    }
    std::lock_guard redirect_lock(redirect_mutex_);
    {
      std::unique_lock lock(state_mutex_);
      if (state_ == State::kFinished) {
        return false;
      }
      if (suspend_count_ > 0) {
        ++suspend_count_;
        return true;
      }
      suspend_count_ = 1;
      state_ = State::kSuspended;
      token_owed_ = true;
      suspend_filter_ = filter;
      suspend_filter_context_ = context;
      suspend_result_.store(kRedirectWaiting, std::memory_order_relaxed);
      suspend_pending_.store(true, std::memory_order_release);
      if (pthread_kill(thread_, GetSystemSignal(SignalType::kThreadSuspend)) != 0) {
        suspend_pending_.store(false, std::memory_order_relaxed);
        suspend_count_ = 0;
        token_owed_ = false;
        state_ = State::kRunning;
        return false;
      }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (suspend_result_.load(std::memory_order_acquire) == kRedirectWaiting) {
      if (std::chrono::steady_clock::now() >= deadline &&
          suspend_pending_.exchange(false, std::memory_order_acq_rel)) {
        break;
      }
      sched_yield();
    }
    if (suspend_result_.load(std::memory_order_acquire) == kRedirectTaken) {
      return true;
    }
    std::unique_lock lock(state_mutex_);
    suspend_count_ = 0;
    token_owed_ = false;
    state_ = State::kRunning;
    return false;
  }

  void HandleSuspend(void* signal_context) {
    if (suspend_pending_.exchange(false, std::memory_order_acq_rel)) {
      if (!suspend_filter_(SignalPC(signal_context), suspend_filter_context_)) {
        suspend_result_.store(kRedirectRefused, std::memory_order_release);
        return;
      }
      suspend_result_.store(kRedirectTaken, std::memory_order_release);
      WaitSuspended();
      return;
    }
    if (park_requests_.load(std::memory_order_acquire) > 0) {
      if (t_host_code_depth) {
        t_park_held = true;
        return;
      }
      ParkIfRequested();
    }
  }

  /** Takes one outstanding park request and parks on it; nothing when none is left. */
  void ParkIfRequested() {
    u32 requests = park_requests_.load(std::memory_order_acquire);
    while (requests && !park_requests_.compare_exchange_weak(requests, requests - 1,
                                                             std::memory_order_acq_rel)) {
    }
    if (requests) {
      WaitSuspended();
    }
  }

  bool Redirect(Thread::RedirectFilter filter, void* context, void (*target)()) {
    WaitStarted();
    if (pthread_equal(thread_, pthread_self())) {
      return false;
    }
    std::lock_guard lock(redirect_mutex_);
    InstallSignalHandler(SignalType::kThreadUserCallback);
    redirect_filter_ = filter;
    redirect_context_ = context;
    redirect_target_ = target;
    redirect_result_.store(kRedirectWaiting, std::memory_order_relaxed);
    redirect_pending_.store(true, std::memory_order_release);
    {
      std::lock_guard state_lock(state_mutex_);
      if (state_ == State::kFinished ||
          pthread_kill(thread_, GetSystemSignal(SignalType::kThreadUserCallback)) != 0) {
        redirect_pending_.store(false, std::memory_order_relaxed);
        return false;
      }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (redirect_result_.load(std::memory_order_acquire) == kRedirectWaiting) {
      if (std::chrono::steady_clock::now() >= deadline &&
          redirect_pending_.exchange(false, std::memory_order_acq_rel)) {
        return false;
      }
      sched_yield();
    }
    return redirect_result_.load(std::memory_order_acquire) == kRedirectTaken;
  }

  void HandleRedirect([[maybe_unused]] int signal, void* signal_context) {
    if (!redirect_pending_.exchange(false, std::memory_order_acq_rel)) {
      return;
    }
    const auto target = redirect_target_;
    if (!redirect_filter_(SignalPC(signal_context), redirect_context_)) {
      redirect_result_.store(kRedirectRefused, std::memory_order_release);
      return;
    }
    redirect_result_.store(kRedirectTaken, std::memory_order_release);
#if REX_PLATFORM_MAC
    detail::CallOnSignalReturn(signal_context, target);
#else
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, signal);
    pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
    target();
#endif
  }

  void WaitStarted() const {
    std::unique_lock lock(state_mutex_);
    state_mutex_.Wait(state_signal_, [this] { return state_ != State::kUninitialized; });
  }

  /** Blocks until resumed. Safe in a signal handler. */
  void WaitSuspended() {
    int ret;
    do {
      ret = sem_wait(GetSuspendSemPtr());
    } while (ret == -1 && errno == EINTR);
  }

  // NOLINTNEXTLINE(performance-no-int-to-ptr): the cross platform native handle is a pointer
  void* GetNativeHandle() const override { return reinterpret_cast<void*>(thread_); }

 private:
  static void* ThreadStartRoutine(void* parameter);
  void SignalExit(int exit_code) {
    std::lock_guard<std::mutex> lock(mutex_);
    exit_code_ = exit_code;
    signaled_ = true;
    NotifyWaiters();
  }
  bool GetSignaled() const override { return signaled_; }
  void PostExecution() override {
    if (thread_ && !std::exchange(joined_, true)) {
      pthread_join(thread_, nullptr);
    }
#if defined(__APPLE__)
    if (suspend_sem_ != SEM_FAILED) {
      sem_close(suspend_sem_);
      suspend_sem_ = SEM_FAILED;
    }
#else
    sem_destroy(&suspend_sem_);
#endif
  }
  static constexpr int kRedirectWaiting = 0;
  static constexpr int kRedirectRefused = 1;
  static constexpr int kRedirectTaken = 2;

  pthread_t thread_;
  std::mutex redirect_mutex_;
  std::atomic<bool> redirect_pending_{false};
  std::atomic<int> redirect_result_{kRedirectWaiting};
  Thread::RedirectFilter redirect_filter_ = nullptr;
  void* redirect_context_ = nullptr;
  void (*redirect_target_)() = nullptr;
  std::atomic<bool> suspend_pending_{false};
  std::atomic<int> suspend_result_{kRedirectWaiting};
  std::atomic<u32> park_requests_{0};
  Thread::RedirectFilter suspend_filter_ = nullptr;
  void* suspend_filter_context_ = nullptr;
  bool signaled_;
  bool joined_ = false;
  bool owns_thread_ = false;
  int exit_code_;
  State state_;       /**< Protected by state_mutex_. */
  u32 suspend_count_; /**< Protected by state_mutex_. */
  /** True when a WaitSuspended() consumer will drain one suspend_sem_ token on 1 -> 0 Resume. */
  bool token_owed_ = false;
#if defined(__APPLE__)
  sem_t* suspend_sem_ = SEM_FAILED;
  sem_t* GetSuspendSemPtr() { return suspend_sem_; }
#else
  sem_t suspend_sem_;
  sem_t* GetSuspendSemPtr() { return &suspend_sem_; }
#endif
  mutable SuspendSafeMutex state_mutex_;
  mutable std::mutex callback_mutex_;
  mutable std::condition_variable state_signal_;
  std::deque<rex::MoveOnlyFunction<void()>> user_callbacks_;
  std::atomic<bool> has_pending_user_callbacks_{false};
  Waiter waiter_;
#if defined(__APPLE__)
  void SignalWake() {
    const int fd = wake_write_.load();
    if (fd != -1) {
      const char one = 1;
      [[maybe_unused]] const ssize_t posted = write(fd, &one, sizeof(one));
    }
  }
  int wake_read_ = -1;
  std::atomic<int> wake_write_{-1};
#endif
#if REX_PLATFORM_ANDROID
  mutable std::mutex android_pre_api_26_name_mutex_;
  char android_pre_api_26_name_[16];
#endif
};

class PosixWaitHandle {
 public:
  virtual ~PosixWaitHandle();
  virtual PosixConditionBase& GetCondition() = 0;
};

PosixWaitHandle::~PosixWaitHandle() = default;

thread_local PosixCondition<Thread>* g_current_thread_condition = nullptr;

bool DispatchCurrentThreadUserCallback() {
  if (!g_current_thread_condition) {
    Thread::GetCallingThread();
  }
  return g_current_thread_condition && g_current_thread_condition->DispatchQueuedUserCallbacks();
}

namespace {

class ScopedAlertableState {
 public:
  explicit ScopedAlertableState(bool alertable) : alertable_(alertable) {
    if (alertable_) {
      g_alertable_state = true;
    }
  }
  ~ScopedAlertableState() {
    if (alertable_) {
      g_alertable_state = false;
    }
  }

 private:
  bool alertable_;
};

PosixCondition<Thread>* CurrentThreadCondition() {
  if (!g_current_thread_condition) {
    Thread::GetCallingThread();
  }
  return g_current_thread_condition;
}

}  // namespace

bool CurrentThreadHasUserCallback() {
  auto* thread = CurrentThreadCondition();
  return thread && thread->HasPendingUserCallbacks();
}

Waiter& CurrentWaiter(bool alertable) {
  auto* thread = alertable ? CurrentThreadCondition() : g_current_thread_condition;
  if (thread) {
    return thread->GetWaiter();
  }
  static thread_local Waiter plain_thread_waiter;
  return plain_thread_waiter;
}

WaitRegistration::WaitRegistration(Waiter& waiter, std::span<PosixConditionBase* const> conditions)
    : waiter_(waiter), conditions_(conditions) {
  for (PosixConditionBase* condition : conditions_) {
    condition->Register(waiter_);
  }
}

void WaitRegistration::Release() {
  for (PosixConditionBase* condition : conditions_) {
    condition->Unregister(waiter_);
  }
  conditions_ = {};
}

/** Exposes a condition object as a wait handle. */
template <typename T>
class PosixConditionHandle : public T, public PosixWaitHandle {
 public:
  PosixConditionHandle() = default;
  explicit PosixConditionHandle(bool);
  explicit PosixConditionHandle(pthread_t thread);
  PosixConditionHandle(bool manual_reset, bool initial_state);
  PosixConditionHandle(int initial_count, int maximum_count);
  ~PosixConditionHandle() override = default;

  PosixCondition<T>& GetCondition() override { return handle_; }
  void* GetNativeHandle() const override { return handle_.GetNativeHandle(); }

 protected:
  PosixCondition<T> handle_;
  friend PosixCondition<T>;
};

template <>
PosixConditionHandle<Semaphore>::PosixConditionHandle(int initial_count, int maximum_count)
    : handle_(initial_count, maximum_count) {}

template <>
PosixConditionHandle<Mutant>::PosixConditionHandle(bool initial_owner) : handle_(initial_owner) {}

template <>
PosixConditionHandle<Timer>::PosixConditionHandle(bool manual_reset) : handle_(manual_reset) {}

template <>
PosixConditionHandle<Event>::PosixConditionHandle(bool manual_reset, bool initial_state)
    : handle_(manual_reset, initial_state) {}

template <>
PosixConditionHandle<Thread>::PosixConditionHandle(pthread_t thread) : handle_(thread) {}

WaitResult Wait(WaitHandle* wait_handle, bool is_alertable, std::chrono::milliseconds timeout) {
  SpinScope spin;  // wait mechanics count as spin in the deterministic bench
  auto posix_wait_handle = dynamic_cast<PosixWaitHandle*>(wait_handle);
  if (posix_wait_handle == nullptr) {
    return WaitResult::kFailed;
  }
  ScopedAlertableState alertable_state_guard(is_alertable);
  PosixConditionBase* condition = &posix_wait_handle->GetCondition();
  return PosixConditionBase::WaitMultiple(std::span(&condition, 1), false, is_alertable,
                                          MakeDeadline(timeout))
      .first;
}

namespace {

int EventPollFD(WaitHandle* event) {
  auto* condition = dynamic_cast<PosixConditionHandle<Event>*>(event);
  return condition ? condition->GetCondition().GetPollFD() : -1;
}

}  // namespace

int SocketPrepare(SocketHandle handle, WaitHandle* event) {
  const int flags = fcntl(static_cast<int>(handle), F_GETFL);
  if (flags == -1) {
    return -1;
  }
#if defined(SO_NOSIGPIPE)
  const int enable = 1;
  if (setsockopt(static_cast<int>(handle), SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof(enable)) !=
      0) {
    return -1;
  }
#endif
  if (fcntl(static_cast<int>(handle), F_SETFL, flags | O_NONBLOCK) == -1) {
    return -1;
  }
  return EventPollFD(event) == -1 ? -1 : 0;
}

WaitResult WaitSockets(std::span<const SocketWait> sockets, bool alertable,
                       std::chrono::milliseconds timeout) {
  std::vector<pollfd> fds;
  fds.reserve(sockets.size());
  for (const SocketWait& socket : sockets) {
    short events = 0;
    if ((socket.ready & SocketReady::kRead) != SocketReady::kNone) {
      events |= POLLIN;
    }
    if ((socket.ready & SocketReady::kWrite) != SocketReady::kNone) {
      events |= POLLOUT;
    }
    if ((socket.ready & SocketReady::kExcept) != SocketReady::kNone) {
      events |= POLLPRI;
    }
    fds.push_back({static_cast<int>(socket.handle), events, 0});
  }
  for (const SocketWait& socket : sockets) {
    const int event_fd = EventPollFD(socket.event);
    if (event_fd != -1 &&
        std::ranges::none_of(fds, [event_fd](const pollfd& fd) { return fd.fd == event_fd; })) {
      fds.push_back({event_fd, POLLIN, 0});
    }
  }
  const auto deadline = MakeDeadline(timeout);
  ScopedAlertableState alertable_state_guard(alertable);
#if defined(__APPLE__)
  PosixCondition<Thread>* thread = alertable ? CurrentThreadCondition() : nullptr;
  const size_t socket_fds = fds.size();
  if (thread && thread->WakeReadFD() != -1) {
    fds.push_back({thread->WakeReadFD(), POLLIN, 0});
  }
  while (true) {
    if (thread) {
      thread->DrainWake();
    }
    if (alertable && DispatchCurrentThreadUserCallback()) {
      return WaitResult::kUserCallback;
    }
    int poll_timeout = -1;
    if (deadline != Deadline::max()) {
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
          std::max(deadline - std::chrono::steady_clock::now(),
                   std::chrono::steady_clock::duration::zero()));
      poll_timeout = static_cast<int>(remaining.count());
    }
    const int ready = poll(fds.data(), fds.size(), poll_timeout);
    if (ready > 0 && std::any_of(fds.begin(), fds.begin() + socket_fds,
                                 [](const pollfd& fd) { return fd.revents != 0; })) {
      return WaitResult::kSuccess;
    }
    if (ready < 0 && errno != EINTR) {
      return WaitResult::kFailed;
    }
    if (DeadlinePassed(deadline)) {
      return WaitResult::kTimeout;
    }
  }
#else
  sigset_t callback;
  sigemptyset(&callback);
  sigaddset(&callback, GetSystemSignal(SignalType::kThreadUserCallback));
  sigset_t saved;
  pthread_sigmask(SIG_BLOCK, &callback, &saved);
  sigset_t during = saved;
  if (alertable) {
    sigdelset(&during, GetSystemSignal(SignalType::kThreadUserCallback));
  }
  WaitResult result = WaitResult::kFailed;
  while (true) {
    if (alertable && DispatchCurrentThreadUserCallback()) {
      result = WaitResult::kUserCallback;
      break;
    }
    timespec left{};
    timespec* left_ptr = nullptr;
    if (deadline != std::chrono::steady_clock::time_point::max()) {
      left = DurationToTimeSpec(std::max(deadline - std::chrono::steady_clock::now(),
                                         std::chrono::steady_clock::duration::zero()));
      left_ptr = &left;
    }
    const int ready = ppoll(fds.data(), fds.size(), left_ptr, &during);
    if (ready > 0) {
      result = WaitResult::kSuccess;
      break;
    }
    if (ready == 0) {
      result = WaitResult::kTimeout;
      break;
    }
    if (errno != EINTR) {
      break;
    }
  }
  pthread_sigmask(SIG_SETMASK, &saved, nullptr);
  return result;
#endif
}

WaitResult SignalAndWait(WaitHandle* wait_handle_to_signal, WaitHandle* wait_handle_to_wait_on,
                         bool is_alertable, std::chrono::milliseconds timeout) {
  auto posix_wait_handle_to_signal = dynamic_cast<PosixWaitHandle*>(wait_handle_to_signal);
  auto posix_wait_handle_to_wait_on = dynamic_cast<PosixWaitHandle*>(wait_handle_to_wait_on);
  if (posix_wait_handle_to_signal == nullptr || posix_wait_handle_to_wait_on == nullptr) {
    return WaitResult::kFailed;
  }
  ScopedAlertableState alertable_state_guard(is_alertable);
  PosixConditionBase* condition = &posix_wait_handle_to_wait_on->GetCondition();
  return PosixConditionBase::WaitMultiple(std::span(&condition, 1), false, is_alertable,
                                          MakeDeadline(timeout),
                                          &posix_wait_handle_to_signal->GetCondition())
      .first;
}

std::pair<WaitResult, size_t> WaitMultiple(WaitHandle* wait_handles[], size_t wait_handle_count,
                                           bool wait_all, bool is_alertable,
                                           std::chrono::milliseconds timeout) {
  SpinScope spin;  // wait mechanics count as spin in the deterministic bench
  PointerList<kInlineWaitObjects> conditions(wait_handle_count);
  for (size_t i = 0u; i < wait_handle_count; ++i) {
    auto handle = dynamic_cast<PosixWaitHandle*>(wait_handles[i]);
    if (handle == nullptr) {
      return std::make_pair(WaitResult::kFailed, 0);
    }
    conditions.data()[i] = &handle->GetCondition();
  }
  ScopedAlertableState alertable_state_guard(is_alertable);
  return PosixConditionBase::WaitMultiple(conditions.span(), wait_all, is_alertable,
                                          MakeDeadline(timeout));
}

class PosixEvent : public PosixConditionHandle<Event> {
 public:
  PosixEvent(bool manual_reset, bool initial_state)
      : PosixConditionHandle(manual_reset, initial_state) {}
  ~PosixEvent() override = default;
  void Set() override { handle_.Signal(); }
  void Reset() override { handle_.Reset(); }
  void Pulse() override { handle_.Pulse(); }
};

std::unique_ptr<Event> Event::CreateManualResetEvent(bool initial_state) {
  return std::make_unique<PosixEvent>(true, initial_state);
}

std::unique_ptr<Event> Event::CreateAutoResetEvent(bool initial_state) {
  return std::make_unique<PosixEvent>(false, initial_state);
}

class PosixSemaphore : public PosixConditionHandle<Semaphore> {
 public:
  PosixSemaphore(int initial_count, int maximum_count)
      : PosixConditionHandle(initial_count, maximum_count) {}
  ~PosixSemaphore() override = default;
  bool Release(int release_count, int* out_previous_count) override {
    if (release_count < 1) {
      return false;
    }
    return handle_.Release(release_count, out_previous_count);
  }
};

std::optional<int> Semaphore::QueryCount() {
  auto* semaphore = dynamic_cast<PosixSemaphore*>(this);
  if (!semaphore) {
    return std::nullopt;
  }
  return semaphore->GetCondition().GetCount();
}

std::unique_ptr<Semaphore> Semaphore::Create(int initial_count, int maximum_count) {
  if (initial_count < 0 || initial_count > maximum_count || maximum_count <= 0) {
    return nullptr;
  }
  return std::make_unique<PosixSemaphore>(initial_count, maximum_count);
}

class PosixMutant : public PosixConditionHandle<Mutant> {
 public:
  explicit PosixMutant(bool initial_owner) : PosixConditionHandle(initial_owner) {}
  ~PosixMutant() override = default;
  bool Release() override { return handle_.Release(); }
};

std::unique_ptr<Mutant> Mutant::Create(bool initial_owner) {
  return std::make_unique<PosixMutant>(initial_owner);
}

class PosixTimer : public PosixConditionHandle<Timer> {
  using WClock = Timer::WindowsClock;
  using GClock = Timer::SteadyClock;

 public:
  explicit PosixTimer(bool manual_reset) : PosixConditionHandle(manual_reset) {}
  ~PosixTimer() override = default;

  bool SetOnceAfter(rex::HundredNanoseconds rel_time,
                    std::function<void()> opt_callback = nullptr) override {
    return SetOnceAt(GClock::now() + rel_time, std::move(opt_callback));
  }
  bool SetOnceAt(WClock::time_point due_time,
                 std::function<void()> opt_callback = nullptr) override {
    return SetOnceAt(std::chrono::clock_cast<GClock>(due_time), std::move(opt_callback));
  };
  bool SetOnceAt(GClock::time_point due_time,
                 std::function<void()> opt_callback = nullptr) override {
    handle_.SetOnce(due_time, std::move(opt_callback));
    return true;
  }

  bool SetRepeatingAfter(rex::HundredNanoseconds rel_time, std::chrono::milliseconds period,
                         std::function<void()> opt_callback = nullptr) override {
    return SetRepeatingAt(GClock::now() + rel_time, period, std::move(opt_callback));
  }
  bool SetRepeatingAt(WClock::time_point due_time, std::chrono::milliseconds period,
                      std::function<void()> opt_callback = nullptr) override {
    return SetRepeatingAt(std::chrono::clock_cast<GClock>(due_time), period,
                          std::move(opt_callback));
  }
  bool SetRepeatingAt(GClock::time_point due_time, std::chrono::milliseconds period,
                      std::function<void()> opt_callback = nullptr) override {
    handle_.SetRepeating(due_time, period, std::move(opt_callback));
    return true;
  }
  bool Cancel() override {
    handle_.Cancel();
    return true;
  }
  bool Reset() override {
    handle_.Reset();
    return true;
  }
};

std::unique_ptr<Timer> Timer::CreateManualResetTimer() {
  return std::make_unique<PosixTimer>(true);
}

std::unique_ptr<Timer> Timer::CreateSynchronizationTimer() {
  return std::make_unique<PosixTimer>(false);
}

class PosixThread : public PosixConditionHandle<Thread> {
 public:
  PosixThread() = default;
  explicit PosixThread(pthread_t thread) : PosixConditionHandle(thread) {}
  ~PosixThread() override = default;

  bool Initialize(CreationParameters params, rex::MoveOnlyFunction<void()> start_routine) {
    auto start_data = std::make_unique<ThreadStartData>(std::move(start_routine), false, this);
    return handle_.Initialize(params, std::move(start_data));
  }

  void SetName(std::string name) override {
    handle_.WaitStarted();
    Thread::SetName(name);
    if (name.length() > 15) {
      name = name.substr(0, 15);
    }
    handle_.SetName(name);
  }

  u32 GetSystemID() const override { return handle_.GetSystemID(); }

  u64 GetAffinityMask() override { return handle_.GetAffinityMask(); }
  void SetAffinityMask(u64 mask) override { handle_.SetAffinityMask(mask); }

  int GetPriority() override { return handle_.GetPriority(); }
  void SetPriority(int new_priority) override { handle_.SetPriority(new_priority); }

  void QueueUserCallback(rex::MoveOnlyFunction<void()> callback) override {
    handle_.QueueUserCallback(std::move(callback));
  }

  bool Resume(u32* out_previous_suspend_count) override {
    return handle_.Resume(out_previous_suspend_count);
  }

  bool Suspend(u32* out_previous_suspend_count) override {
    return handle_.Suspend(out_previous_suspend_count);
  }

  bool Redirect(RedirectFilter filter, void* context, void (*target)()) override {
    return handle_.Redirect(filter, context, target);
  }

  void WaitSuspended() { handle_.WaitSuspended(); }

  bool RefuseGrants() { return handle_.GetWaiter().TryRefuse(); }

  bool SuspendIf(RedirectFilter filter, void* context) override {
    return handle_.SuspendIf(filter, context);
  }

  void HandleSuspend(void* signal_context) { handle_.HandleSuspend(signal_context); }

  void ParkIfRequested() { handle_.ParkIfRequested(); }

  void HandleRedirect(int signal, void* signal_context) {
    handle_.HandleRedirect(signal, signal_context);
  }
};

thread_local PosixThread* g_current_thread = nullptr;
thread_local std::unique_ptr<PosixThread> g_owned_current_thread;
thread_local bool g_catches_exit = false;

// Blocks the suspend and user-callback signals on the calling thread, right before it ends. From
// then on the thread tears down its thread-local storage, and a signal landing then runs
// SignalHandler while libmalloc is mid-free: its thread_local access can re-instantiate the TLV
// block (a malloc), which aborts with "Trying to recursively lock an os_unfair_lock". Seen at quit,
// when the title's threads are woken while some are exiting. A blocked signal still pending when
// the thread dies is discarded.
static void BlockThreadSignalsForExit() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, GetSystemSignal(SignalType::kThreadSuspend));
  sigaddset(&set, GetSystemSignal(SignalType::kThreadUserCallback));
  pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

void* PosixCondition<Thread>::ThreadStartRoutine(void* parameter) {
#if !REX_PLATFORM_ANDROID
  if (pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, nullptr) != 0) {
    REX_ASSERT_ALWAYS();
  }
#endif
  SetCurrentThreadName("");
  PrepareThreadForCrash();
#if defined(__APPLE__)
  // Every thread (game, render, audio) at the user-interactive QoS class, as the main thread
  // already is: the default class lets macOS move them to efficiency cores and delay their
  // wake-ups. Only a thread itself can set its class once it runs.
  if (const int qos_result = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
      qos_result != 0) {
    REXSYS_WARN("guest thread QoS: user-interactive refused ({})", qos_result);
  }
#endif

  std::unique_ptr<ThreadStartData> start_data(static_cast<ThreadStartData*>(parameter));
  REX_ASSERT(start_data != nullptr);
  REX_ASSERT(start_data->thread_obj != nullptr);

  auto thread = dynamic_cast<PosixThread*>(start_data->thread_obj);
  auto start_routine = std::move(start_data->start_routine);
  auto create_suspended = start_data->create_suspended;
  start_data.reset();

  g_current_thread = thread;
  g_current_thread_condition = &thread->handle_;
  {
    std::unique_lock lock(thread->handle_.state_mutex_);
    thread->handle_.state_ = create_suspended ? State::kSuspended : State::kRunning;
    // Armed with the started state, or Resume sees suspend_count_ 0 and the wait never ends.
    if (create_suspended) {
      thread->handle_.suspend_count_ = 1;
      thread->handle_.token_owed_ = true;
    }
    thread->handle_.state_signal_.notify_all();
  }

  if (create_suspended) {
    // Park on the suspend semaphore, not the condition variable: Resume() posts one token whenever the
    // count reaches 0, and a token nobody takes makes the next Suspend() return at once.
    thread->handle_.WaitSuspended();
  }

  i32 exit_code = 0;
  g_catches_exit = true;
  try {
    start_routine();
  } catch (const ThreadStop& stop) {
    exit_code = stop.exit_code;
  }
  g_catches_exit = false;

  PosixCondition<Mutant>::AbandonOwnedBy(pthread_self());
  {
    std::unique_lock lock(thread->handle_.state_mutex_);
    thread->handle_.state_ = State::kFinished;
  }

  detail::RemoveThread();
  thread->handle_.SignalExit(exit_code);

  BlockThreadSignalsForExit();
  g_current_thread = nullptr;
  g_current_thread_condition = nullptr;
  return nullptr;
}

std::unique_ptr<Thread> Thread::Create(CreationParameters params,
                                       rex::MoveOnlyFunction<void()> start_routine) {
  InstallSignalHandler(SignalType::kThreadSuspend);
  InstallSignalHandler(SignalType::kThreadUserCallback);
  auto thread = std::make_unique<PosixThread>();
  if (!thread->Initialize(params, std::move(start_routine)))
    return nullptr;
  REX_ASSERT(thread != nullptr);
  return thread;
}

Thread* Thread::GetCallingThread() {
  if (g_current_thread) {
    return g_current_thread;
  }

  // Threads not created by Thread::Create need the process wide handlers for suspend and APC.
  InstallSignalHandler(SignalType::kThreadSuspend);
  InstallSignalHandler(SignalType::kThreadUserCallback);

  pthread_t handle = pthread_self();

  g_owned_current_thread = std::make_unique<PosixThread>(handle);
  g_current_thread = g_owned_current_thread.get();
  g_current_thread_condition = &g_current_thread->GetCondition();

  return g_current_thread;
}

void Thread::Exit(int exit_code) {
  if (!g_catches_exit) {
    REXSYS_FATAL("Thread::Exit called on a thread that Thread::Create did not start");
  }
  throw ThreadStop{exit_code};
}

bool RefuseGrants(Thread& thread) {
  return static_cast<PosixThread&>(thread).RefuseGrants();
}

void SetCurrentThreadName(const std::string_view name) {
#if defined(__APPLE__)
  pthread_setname_np(std::string(name).c_str());
#else
  pthread_setname_np(pthread_self(), std::string(name).c_str());
#endif
#if REX_PLATFORM_ANDROID
  if (!g_android_pthread_getname_np && current_thread) {
    current_thread->GetCondition().SetAndroidPreAPI26Name(name);
  }
#endif
}

void SetCurrentThreadPriority(i32 priority) {
  ApplyThreadPriority(pthread_self(), priority);
}

// Parks on a suspend that arrived in host code, now that the thread is back in game code.
static void ParkIfHeld() {
  if (t_park_held) {
    t_park_held = false;
    if (g_current_thread) {
      g_current_thread->ParkIfRequested();
    }
  }
}

HostCodeScope::HostCodeScope() {
  t_host_code_depth = t_host_code_depth + 1;
}

HostCodeScope::~HostCodeScope() {
  t_host_code_depth = t_host_code_depth - 1;
  if (!t_host_code_depth) {
    ParkIfHeld();
  }
}

GameCodeScope::GameCodeScope() : host_depth_(t_host_code_depth) {
  t_host_code_depth = 0;
  ParkIfHeld();
}

GameCodeScope::~GameCodeScope() {
  t_host_code_depth = host_depth_;
}

static void SignalHandler(int signal, siginfo_t* /*info*/, void* context) {
  switch (GetSystemSignalType(signal)) {
    case SignalType::kThreadSuspend: {
      if (!g_current_thread) {
        return;
      }
      g_current_thread->HandleSuspend(context);
    } break;
    case SignalType::kThreadUserCallback: {
      if (g_current_thread) {
        g_current_thread->HandleRedirect(signal, context);
      }
    } break;
    default:
      REX_ASSERT_ALWAYS();
  }
}

}  // namespace rex::platform

namespace rex::thread {

std::string SetThreadAudioPriority(std::string_view policy, rex::platform::Thread* thread) {
#if defined(__APPLE__)
  const pthread_t target =
      thread ? reinterpret_cast<pthread_t>(thread->GetNativeHandle()) : pthread_self();
  if (policy == "realtime") {
    // One 256-sample block at 48 kHz is 5.33 ms: the thread asks for that period, may compute for
    // up to 2 ms of it and must finish within the period. A thread that keeps overrunning its
    // computation is demoted by the kernel to the default policy (the fail-safe), so a spinning
    // guest thread cannot take a core for good.
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    const double abs_per_ms = 1e6 * double(timebase.denom) / double(timebase.numer);
    thread_time_constraint_policy_data_t constraint{};
    constraint.period = static_cast<u32>(5.333 * abs_per_ms);
    constraint.computation = static_cast<u32>(2.0 * abs_per_ms);
    constraint.constraint = static_cast<u32>(5.333 * abs_per_ms);
    constraint.preemptible = 1;
    const kern_return_t result = thread_policy_set(
        pthread_mach_thread_np(target), THREAD_TIME_CONSTRAINT_POLICY,
        reinterpret_cast<thread_policy_t>(&constraint), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    return result == KERN_SUCCESS
               ? std::string("real-time (time constraint 5.33 ms, 2 ms computation)")
               : "real-time REFUSED (" + std::to_string(result) + ")";
  }
  if (policy == "fifo") {
    sched_param param{};
    param.sched_priority = 47;
    const int result = pthread_setschedparam(target, SCHED_FIFO, &param);
    return result == 0 ? std::string("fixed priority 47 (SCHED_FIFO)")
                       : "SCHED_FIFO 47 REFUSED (" + std::to_string(result) + ")";
  }
  return "unchanged (audio_thread_policy = " + std::string(policy) + ")";
#else
  (void)policy;
  (void)thread;
  return "unchanged (no audio scheduling class on this platform)";
#endif
}

}  // namespace rex::thread

