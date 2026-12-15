/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/kernel/object/object.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <type_traits>
#include <variant>
#include <vector>

#include <rex/assert.h>
#include <rex/chrono.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/object/object_block.h>
#include <rex/kernel/object/kernel_object.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/types/io.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/guest_allocator.h>
#include <rex/platform/sync.h>
#include <rex/kernel/object/object_table.h>
#include <rex/thread_audio.h>

#include "kernel/thread_spin.h"
#include "kernel/thread_wait.h"

namespace rex::kernel {

namespace {

struct WaitTarget {
  ThreadPin thread;
  rex::platform::WaitHandle* handle = nullptr;
  MutantObject* mutant = nullptr;
};

bool IsSignalledFromAudio(const ObjectPin& object) {
  if (const auto* ev = std::get_if<EventObject>(&object.GetData())) {
    return ev->signalled_from_audio.load(std::memory_order_relaxed);
  }
  if (const auto* sem = std::get_if<SemaphoreObject>(&object.GetData())) {
    return sem->signalled_from_audio.load(std::memory_order_relaxed);
  }
  return false;
}

void NoteSignalledIfAudio(const ObjectPin& object) {
  if (!rex::thread::OnAudioDispatchThread()) {
    return;
  }
  if (auto* ev = std::get_if<EventObject>(&object.GetData())) {
    ev->signalled_from_audio.store(true, std::memory_order_relaxed);
  } else if (auto* sem = std::get_if<SemaphoreObject>(&object.GetData())) {
    sem->signalled_from_audio.store(true, std::memory_order_relaxed);
  }
}

void NoteFeederIfAudioObject(const ObjectPin& object) {
  if (!rex::thread::OnAudioDispatchThread() && IsSignalledFromAudio(object)) {
    rex::thread::NoteAudioFeeder();
  }
}

rex::platform::WaitHandle* HandleOf(ObjectData& data) {
  return std::visit(
      [](auto& object) -> rex::platform::WaitHandle* {
        using T = std::decay_t<decltype(object)>;
        if constexpr (std::is_same_v<T, EventObject>) {
          return object.event.get();
        } else if constexpr (std::is_same_v<T, SemaphoreObject>) {
          return object.semaphore.get();
        } else if constexpr (std::is_same_v<T, MutantObject>) {
          return object.mutant.get();
        } else if constexpr (std::is_same_v<T, TimerObject>) {
          return object.timer.get();
        } else if constexpr (std::is_same_v<T, NotifyListenerObject>) {
          return object.wait_handle.get();
        } else if constexpr (std::is_same_v<T, FileObject>) {
          return object.async_event.get();
        } else {
          return nullptr;
        }
      },
      data);
}

WaitTarget TargetOf(TitleRuntime& runtime, const ObjectPin& object) {
  REX_ASSERT(object);
  WaitTarget target;
  if (auto* ref = std::get_if<ThreadRef>(&object.GetData())) {
    target.thread = runtime.GetThreadRegistry().Find(ref->thread_id);
    target.handle = target.thread ? target.thread->GetThread() : nullptr;
  } else {
    target.handle = HandleOf(object.GetData());
    target.mutant = std::get_if<MutantObject>(&object.GetData());
  }
  return target;
}

template <typename Wait, typename IsCallback>
auto WaitGuest(u32 alertable, std::chrono::milliseconds timeout, Wait wait,
               IsCallback is_callback) {
  using Result = decltype(wait(timeout));
  if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
    if constexpr (std::is_same_v<Result, rex::platform::WaitResult>) {
      return rex::platform::WaitResult::kUserCallback;
    } else {
      return Result{rex::platform::WaitResult::kUserCallback, 0};
    }
  }
  using clock = std::chrono::steady_clock;
  const bool infinite = timeout == std::chrono::milliseconds::max();
  const auto deadline = infinite ? clock::time_point::max() : clock::now() + timeout;
  while (true) {
    auto result = wait(timeout);
    if (!is_callback(result)) {
      return result;
    }
    KernelThread::CheckStop();
    if (alertable) {
      return result;
    }
    if (!infinite) {
      timeout = std::max(std::chrono::ceil<std::chrono::milliseconds>(deadline - clock::now()),
                         std::chrono::milliseconds(0));
    }
  }
}

bool IsCallback(rex::platform::WaitResult result) {
  return result == rex::platform::WaitResult::kUserCallback;
}

std::chrono::milliseconds TimeoutOf(u64* opt_timeout) {
  return opt_timeout ? std::chrono::milliseconds(Clock::ScaleGuestDurationMillis(static_cast<u32>(
                           TimeoutFromTicks(static_cast<i64>(*opt_timeout)).count())))
                     : std::chrono::milliseconds::max();
}

// timeout zero = a poll, which feeds the spin-wait backoff.
X_STATUS MapResult(rex::platform::WaitResult result, std::chrono::milliseconds timeout) {
  switch (result) {
    case rex::platform::WaitResult::kSuccess:
      return X_STATUS_SUCCESS;
    case rex::platform::WaitResult::kUserCallback:
      return X_STATUS_USER_APC;
    case rex::platform::WaitResult::kTimeout:
      rex::platform::MaybeYield();
      if (timeout.count() == 0) NoteGuestPoll();
      return X_STATUS_TIMEOUT;
    default:
      return X_STATUS_ABANDONED_WAIT_0;
  }
}

}  // namespace

rex::platform::WaitResult WaitHostObject(rex::platform::WaitHandle* handle,
                                         std::chrono::milliseconds timeout) {
  return WaitGuest(
      0, timeout, [handle](auto left) { return rex::platform::Wait(handle, true, left); },
      IsCallback);
}

rex::platform::WaitResult WaitHostSockets(std::span<const rex::platform::SocketWait> sockets,
                                          std::chrono::milliseconds timeout) {
  return WaitGuest(
      0, timeout, [sockets](auto left) { return rex::platform::WaitSockets(sockets, true, left); },
      IsCallback);
}

namespace {

constexpr u64 kTicksPerMs = 10000;
constexpr u64 kLongestMs = 0xFFFFFFFE;

u64 RemainingTicks(i64 timeout_ticks) {
  if (timeout_ticks < 0) {
    return 0 - static_cast<u64>(timeout_ticks);
  }
  if (timeout_ticks > 0) {
    const u64 now = Clock::QueryGuestSystemTime();
    const u64 deadline = static_cast<u64>(timeout_ticks);
    return deadline > now ? deadline - now : 0;
  }
  return 0;
}

}  // namespace

std::chrono::milliseconds TimeoutFromTicks(i64 timeout_ticks) {
  const u64 ticks = RemainingTicks(timeout_ticks);
  const u64 milliseconds = ticks / kTicksPerMs + (ticks % kTicksPerMs != 0 ? 1 : 0);
  return std::chrono::milliseconds(std::min(milliseconds, kLongestMs));
}

std::chrono::microseconds DelayFromTicks(i64 delay_ticks) {
  constexpr u64 kTicksPerMicrosecond = 10;
  const u64 ticks = std::min<u64>(RemainingTicks(delay_ticks), std::numeric_limits<i64>::max());
  const u64 scaled =
      static_cast<u64>(0 - Clock::ScaleGuestDurationFileTime(-static_cast<i64>(ticks)));
  const u64 microseconds =
      scaled / kTicksPerMicrosecond + (scaled % kTicksPerMicrosecond != 0 ? 1 : 0);
  return std::chrono::microseconds(std::min(microseconds, kLongestMs * 1000));
}

std::string NameFromAttributes(kernel::GuestAddressSpace* memory, u32 obj_attributes_ptr) {
  if (!obj_attributes_ptr) {
    return {};
  }
  auto name = kernel::TranslateAnsiStringAddress(
      memory, *memory->TranslateVirtual<const be_u32*>(obj_attributes_ptr + 4));
  return std::string(name);
}

ObjectBlock AllocObjectBlock(kernel::GuestAddressSpace* memory, u32 size, u32 type_address,
                             WorkspaceHeap* workspace) {
  const u32 total_size = size + sizeof(X_OBJECT_HEADER);
  const u32 mem = workspace ? workspace->Allocate(total_size, false).value_or(0)
                            : memory->SystemHeapAlloc(total_size);
  if (!mem) {
    return {};
  }
  memory->Zero(mem, total_size);
  auto* header = memory->TranslateVirtual<X_OBJECT_HEADER*>(mem);
  header->object_type_ptr = type_address;
  return ObjectBlock{mem + static_cast<u32>(sizeof(X_OBJECT_HEADER)), true, workspace};
}

void FreeObjectBlock(kernel::GuestAddressSpace* memory, u32 address, WorkspaceHeap* workspace) {
  if (!address) {
    return;
  }
  const u32 block = address - sizeof(X_OBJECT_HEADER);
  if (workspace) {
    workspace->Free(block);
  } else {
    memory->SystemHeapFree(block);
  }
}

struct EventWaiterGuard {
  EventObject* event = nullptr;
  u64 observed_before = 0;
  explicit EventWaiterGuard(EventObject* ev) noexcept : event(ev) {
    if (event) {
      observed_before = event->EnterWait(event->manual_reset.load(std::memory_order_relaxed));
    }
  }
  ~EventWaiterGuard() noexcept {
    if (event) {
      event->LeaveWait();
    }
  }
  EventWaiterGuard(const EventWaiterGuard&) = delete;
  EventWaiterGuard& operator=(const EventWaiterGuard&) = delete;
};

X_STATUS Wait(TitleRuntime& runtime, const ObjectPin& object, [[maybe_unused]] u32 wait_reason,
              [[maybe_unused]] u32 processor_mode, u32 alertable, u64* opt_timeout) {
  WaitTarget target = TargetOf(runtime, object);
  if (!target.handle) {
    return X_STATUS_SUCCESS;
  }
  const auto timeout = TimeoutOf(opt_timeout);
  KernelThread::CheckStop();
  KernelThread::WriteKernelTime();
  NoteFeederIfAudioObject(object);

  auto* ev = std::get_if<EventObject>(&object.GetData());
  auto* sem = std::get_if<SemaphoreObject>(&object.GetData());

  // Fast path 1: already-signaled manual-reset event requires no wait-queue registration or mutex.
  // The wait consumes nothing, so a guest that loops on it is polling: feed the spin-wait backoff.
  if (ev && ev->manual_reset.load(std::memory_order_relaxed) &&
      (ev->sync_state.load(std::memory_order_acquire) & EventObject::kDefSignaled) != 0) {
    if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
      return X_STATUS_USER_APC;
    }
    NoteGuestPoll();
    return X_STATUS_SUCCESS;
  }

  // Fast path 2: zero-timeout poll on a definitely-unsignaled event or empty semaphore.
  if (timeout.count() == 0) {
    const bool definitely_unsignaled =
        (ev && (ev->sync_state.load(std::memory_order_seq_cst) &
                (EventObject::kMaybeSignaled | EventObject::kDefSignaled)) == 0) ||
        (sem && (sem->sync_state.load(std::memory_order_seq_cst) &
                 SemaphoreObject::kMaybePositive) == 0);
    if (definitely_unsignaled) {
      if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
        return X_STATUS_USER_APC;
      }
      rex::platform::MaybeYield();
      NoteGuestPoll();
      return X_STATUS_TIMEOUT;
    }
  }

  rex::platform::WaitResult result;
  u32 sem_observed_before = 0;
  {
    EventWaiterGuard waiter_guard(ev);
    if (sem) {
      sem_observed_before = sem->sync_state.load(std::memory_order_seq_cst);
    }
    rex::thread::GuestWaitScope in_wait;
    result = WaitGuest(
        alertable, timeout,
        [&](std::chrono::milliseconds left) {
          return rex::platform::Wait(target.handle, true, left);
        },
        IsCallback);
    if (ev && (result == rex::platform::WaitResult::kTimeout ||
               (result == rex::platform::WaitResult::kSuccess &&
                !ev->manual_reset.load(std::memory_order_relaxed)))) {
      ev->NoteWaitUnsignaled(waiter_guard.observed_before);
    }
  }
  if (sem && result == rex::platform::WaitResult::kTimeout) {
    sem->NoteWaitTimedOut(sem_observed_before);
  }
  NoteFeederIfAudioObject(object);
  KernelThread::CheckStop();
  const X_STATUS status = MapResult(result, timeout);
  // Same as fast path 1 when the event was only maybe-signaled; a wait that really blocked starts
  // a new run in the spin tracker, so it never backs off.
  if (status == X_STATUS_SUCCESS && ev && ev->manual_reset.load(std::memory_order_relaxed)) {
    NoteGuestPoll();
  }
  if ((status == X_STATUS_SUCCESS || status == X_STATUS_ABANDONED_WAIT_0) && target.mutant &&
      target.mutant->OnAcquired(target.handle)) {
    return X_STATUS_ABANDONED_WAIT_0;
  }
  return status;
}

X_STATUS SignalAndWait(TitleRuntime& runtime, const ObjectPin& signal_object,
                       const ObjectPin& wait_object, [[maybe_unused]] u32 wait_reason,
                       [[maybe_unused]] u32 processor_mode, u32 alertable, u64* opt_timeout) {
  WaitTarget signal = TargetOf(runtime, signal_object);
  WaitTarget wait = TargetOf(runtime, wait_object);
  if (!wait.handle) {
    return X_STATUS_SUCCESS;
  }
  KernelThread::CheckStop();
  KernelThread::WriteKernelTime();
  NoteSignalledIfAudio(signal_object);
  NoteFeederIfAudioObject(wait_object);
  if (auto* sig_ev = std::get_if<EventObject>(&signal_object.GetData())) {
    sig_ev->NoteExternalSignal();
  } else if (auto* sig_sem = std::get_if<SemaphoreObject>(&signal_object.GetData())) {
    sig_sem->NoteExternalRelease();
  }
  auto* wait_ev = std::get_if<EventObject>(&wait_object.GetData());
  auto* wait_sem = std::get_if<SemaphoreObject>(&wait_object.GetData());
  bool signaled = !signal.handle;
  const auto timeout = TimeoutOf(opt_timeout);
  rex::platform::WaitResult result;
  u32 sem_observed_before = 0;
  {
    EventWaiterGuard waiter_guard(wait_ev);
    if (wait_sem) {
      sem_observed_before = wait_sem->sync_state.load(std::memory_order_seq_cst);
    }
    rex::thread::GuestWaitScope in_wait;
    result = WaitGuest(
        alertable, timeout,
        [&](std::chrono::milliseconds left) {
          if (signaled) {
            return rex::platform::Wait(wait.handle, true, left);
          }
          signaled = true;
          return rex::platform::SignalAndWait(signal.handle, wait.handle, true, left);
        },
        IsCallback);
    if (wait_ev && (result == rex::platform::WaitResult::kTimeout ||
                    (result == rex::platform::WaitResult::kSuccess &&
                     !wait_ev->manual_reset.load(std::memory_order_relaxed)))) {
      wait_ev->NoteWaitUnsignaled(waiter_guard.observed_before);
    }
  }
  if (wait_sem && result == rex::platform::WaitResult::kTimeout) {
    wait_sem->NoteWaitTimedOut(sem_observed_before);
  }
  NoteFeederIfAudioObject(wait_object);
  KernelThread::CheckStop();
  const X_STATUS status = MapResult(result, timeout);
  if ((status == X_STATUS_SUCCESS || status == X_STATUS_ABANDONED_WAIT_0) && wait.mutant &&
      wait.mutant->OnAcquired(wait.handle)) {
    return X_STATUS_ABANDONED_WAIT_0;
  }
  return status;
}

X_STATUS WaitMultiple(TitleRuntime& runtime, std::span<const ObjectPin> objects, u32 wait_type,
                      [[maybe_unused]] u32 wait_reason, [[maybe_unused]] u32 processor_mode,
                      u32 alertable, u64* opt_timeout) {
  constexpr size_t kInlineWaitCount = 16;
  const size_t count = objects.size();
  const bool use_inline = count <= kInlineWaitCount;

  std::array<WaitTarget, kInlineWaitCount> inline_targets{};
  std::vector<WaitTarget> heap_targets;
  if (!use_inline) {
    heap_targets.resize(count);
  }
  WaitTarget* targets = use_inline ? inline_targets.data() : heap_targets.data();

  std::array<rex::platform::WaitHandle*, kInlineWaitCount> inline_handles{};
  std::vector<rex::platform::WaitHandle*> heap_handles;
  if (!use_inline) {
    heap_handles.reserve(count);
  }
  size_t wait_handle_count = 0;

  size_t idle_index = count;
  for (size_t i = 0; i < count; ++i) {
    WaitTarget target = TargetOf(runtime, objects[i]);
    if (!target.handle) {
      idle_index = std::min(idle_index, i);
    } else if (wait_type ? idle_index == count : true) {
      if (use_inline) {
        inline_handles[wait_handle_count++] = target.handle;
      } else {
        heap_handles.push_back(target.handle);
        ++wait_handle_count;
      }
    }
    targets[i] = std::move(target);
  }
  rex::platform::WaitHandle** wait_handles =
      use_inline ? inline_handles.data() : heap_handles.data();

  if (!wait_type && wait_handle_count == 0) {
    return X_STATUS_SUCCESS;
  }
  const auto timeout = TimeoutOf(opt_timeout);
  KernelThread::CheckStop();
  KernelThread::WriteKernelTime();
  auto note_audio_wait = [&] {
    if (rex::thread::OnAudioDispatchThread()) {
      return;
    }
    for (const ObjectPin& object : objects) {
      if (IsSignalledFromAudio(object)) {
        rex::thread::NoteAudioFeeder();
        break;
      }
    }
  };
  note_audio_wait();

  if (wait_type && idle_index == count) {
    // Fast path for WaitAny: already-signaled manual-reset event or all-unsignaled zero poll.
    bool all_definitely_unsignaled = (timeout.count() == 0);
    for (size_t i = 0; i < count; ++i) {
      if (auto* ev = std::get_if<EventObject>(&objects[i].GetData())) {
        const u64 st = ev->sync_state.load(std::memory_order_seq_cst);
        if (ev->manual_reset.load(std::memory_order_relaxed) &&
            (st & EventObject::kDefSignaled) != 0) {
          if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
            return X_STATUS_USER_APC;
          }
          NoteGuestPoll();  // consumes nothing, like the single-object fast path
          return static_cast<X_STATUS>(i);
        }
        if ((st & (EventObject::kMaybeSignaled | EventObject::kDefSignaled)) != 0) {
          all_definitely_unsignaled = false;
        }
      } else if (auto* sem = std::get_if<SemaphoreObject>(&objects[i].GetData())) {
        if ((sem->sync_state.load(std::memory_order_seq_cst) &
             SemaphoreObject::kMaybePositive) != 0) {
          all_definitely_unsignaled = false;
        }
      } else {
        all_definitely_unsignaled = false;
      }
    }
    if (all_definitely_unsignaled) {
      if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
        return X_STATUS_USER_APC;
      }
      rex::platform::MaybeYield();
      NoteGuestPoll();
      return X_STATUS_TIMEOUT;
    }
  }

  // Track active_waiters on all EventObjects participating in this WaitMultiple.
  std::array<EventObject*, kInlineWaitCount> inline_events{};
  std::vector<EventObject*> heap_events;
  size_t event_count = 0;
  for (size_t i = 0; i < count; ++i) {
    if (auto* ev = std::get_if<EventObject>(&objects[i].GetData())) {
      (void)ev->EnterWait(ev->manual_reset.load(std::memory_order_relaxed));
      if (event_count < kInlineWaitCount) {
        inline_events[event_count++] = ev;
      } else {
        heap_events.push_back(ev);
      }
    }
  }
  struct MultiEventWaiterCleanup {
    EventObject** inline_evs;
    size_t inline_count;
    std::vector<EventObject*>& heap_evs;
    ~MultiEventWaiterCleanup() noexcept {
      for (size_t i = 0; i < inline_count; ++i) {
        inline_evs[i]->LeaveWait();
      }
      for (EventObject* ev : heap_evs) {
        ev->LeaveWait();
      }
    }
  } multi_cleanup{inline_events.data(), event_count, heap_events};

  if (wait_type) {
    std::pair<rex::platform::WaitResult, size_t> result{rex::platform::WaitResult::kSuccess,
                                                        idle_index};
    if (idle_index == count) {
      rex::thread::GuestWaitScope in_wait;
      result = WaitGuest(
          alertable, timeout,
          [&](std::chrono::milliseconds left) {
            return rex::platform::WaitAny(wait_handles, wait_handle_count, true, left);
          },
          [](const auto& r) { return IsCallback(r.first); });
    } else if (wait_handle_count > 0) {
      const auto polled = rex::platform::WaitAny(wait_handles, wait_handle_count, true,
                                                 std::chrono::milliseconds(0));
      if (polled.first == rex::platform::WaitResult::kSuccess) {
        result = polled;
      }
    }
    note_audio_wait();
    KernelThread::CheckStop();
    switch (result.first) {
      case rex::platform::WaitResult::kSuccess:
        if (auto* ev = std::get_if<EventObject>(&objects[result.second].GetData());
            ev && ev->manual_reset.load(std::memory_order_relaxed)) {
          NoteGuestPoll();  // as in the single-object wait
        }
        if (targets[result.second].mutant &&
            targets[result.second].mutant->OnAcquired(targets[result.second].handle)) {
          return static_cast<X_STATUS>(X_STATUS_ABANDONED_WAIT_0 + result.second);
        }
        return static_cast<X_STATUS>(result.second);
      case rex::platform::WaitResult::kUserCallback:
        return X_STATUS_USER_APC;
      case rex::platform::WaitResult::kTimeout:
        rex::platform::MaybeYield();
        if (timeout.count() == 0) NoteGuestPoll();
        return X_STATUS_TIMEOUT;
      case rex::platform::WaitResult::kFailed:
        return X_STATUS_UNSUCCESSFUL;
      default:
        if (targets[result.second].mutant) {
          (void)targets[result.second].mutant->OnAcquired(targets[result.second].handle);
        }
        return static_cast<X_STATUS>(X_STATUS_ABANDONED_WAIT_0 + result.second);
    }
  }
  rex::platform::WaitResult result;
  {
    rex::thread::GuestWaitScope in_wait;
    result = WaitGuest(
        alertable, timeout,
        [&](std::chrono::milliseconds left) {
          return rex::platform::WaitAll(wait_handles, wait_handle_count, true, left);
        },
        IsCallback);
  }
  note_audio_wait();
  KernelThread::CheckStop();
  switch (result) {
    case rex::platform::WaitResult::kSuccess: {
      bool abandoned = false;
      for (size_t i = 0; i < count; ++i) {
        if (targets[i].mutant && targets[i].mutant->OnAcquired(targets[i].handle)) {
          abandoned = true;
        }
      }
      return abandoned ? X_STATUS_ABANDONED_WAIT_0 : X_STATUS_SUCCESS;
    }
    case rex::platform::WaitResult::kUserCallback:
      return X_STATUS_USER_APC;
    case rex::platform::WaitResult::kTimeout:
      rex::platform::MaybeYield();
      if (timeout.count() == 0) NoteGuestPoll();
      return X_STATUS_TIMEOUT;
    default:
      for (size_t i = 0; i < count; ++i) {
        if (targets[i].mutant) {
          (void)targets[i].mutant->OnAcquired(targets[i].handle);
        }
      }
      return X_STATUS_ABANDONED_WAIT_0;
  }
}

}  // namespace rex::kernel
