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
  switch (object.GetType()) {
    case ObjectType::kEvent:
      return std::get<EventObject>(object.GetData())
          .signalled_from_audio.load(std::memory_order_relaxed);
    case ObjectType::kSemaphore:
      return std::get<SemaphoreObject>(object.GetData())
          .signalled_from_audio.load(std::memory_order_relaxed);
    default:
      return false;
  }
}

void NoteSignalledIfAudio(const ObjectPin& object) {
  switch (object.GetType()) {
    case ObjectType::kEvent: {
      auto& ev = std::get<EventObject>(object.GetData());
      if (!ev.signalled_from_audio.load(std::memory_order_relaxed) &&
          rex::thread::OnAudioDispatchThread()) {
        ev.signalled_from_audio.store(true, std::memory_order_relaxed);
      }
      break;
    }
    case ObjectType::kSemaphore: {
      auto& sem = std::get<SemaphoreObject>(object.GetData());
      if (!sem.signalled_from_audio.load(std::memory_order_relaxed) &&
          rex::thread::OnAudioDispatchThread()) {
        sem.signalled_from_audio.store(true, std::memory_order_relaxed);
      }
      break;
    }
    default:
      break;
  }
}

void NoteFeederIfAudioEvent(const EventObject& ev) {
  if (ev.signalled_from_audio.load(std::memory_order_relaxed) &&
      !rex::thread::OnAudioDispatchThread()) {
    rex::thread::NoteAudioFeeder();
  }
}

void NoteFeederIfAudioSemaphore(const SemaphoreObject& sem) {
  if (sem.signalled_from_audio.load(std::memory_order_relaxed) &&
      !rex::thread::OnAudioDispatchThread()) {
    rex::thread::NoteAudioFeeder();
  }
}

void NoteFeederIfAudioObject(const ObjectPin& object) {
  if (IsSignalledFromAudio(object) && !rex::thread::OnAudioDispatchThread()) {
    rex::thread::NoteAudioFeeder();
  }
}

void NoteFeederIfAudioSpan(std::span<const ObjectPin> objects) {
  for (const ObjectPin& object : objects) {
    if (IsSignalledFromAudio(object)) {
      if (!rex::thread::OnAudioDispatchThread()) {
        rex::thread::NoteAudioFeeder();
      }
      return;
    }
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
  const bool poll = timeout.count() == 0;
  const auto deadline =
      (infinite || poll) ? clock::time_point::max() : clock::now() + timeout;
  while (true) {
    auto result = wait(timeout);
    if (!is_callback(result)) {
      return result;
    }
    KernelThread::CheckStop();
    if (alertable) {
      return result;
    }
    if (!infinite && !poll) {
      timeout = std::max(std::chrono::ceil<std::chrono::milliseconds>(deadline - clock::now()),
                         std::chrono::milliseconds(0));
    }
  }
}

bool IsCallback(rex::platform::WaitResult result) {
  return result == rex::platform::WaitResult::kUserCallback;
}

std::chrono::milliseconds TimeoutOf(u64* opt_timeout) {
  if (!opt_timeout) {
    return std::chrono::milliseconds::max();
  }
  const i64 ticks = static_cast<i64>(*opt_timeout);
  if (ticks == 0) {
    return std::chrono::milliseconds(0);
  }
  return std::chrono::milliseconds(
      Clock::ScaleGuestDurationMillis(static_cast<u32>(TimeoutFromTicks(ticks).count())));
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
  const ObjectType type = object.GetType();
  EventObject* ev = nullptr;
  SemaphoreObject* sem = nullptr;
  MutantObject* mutant = nullptr;
  ThreadPin thread_pin;
  rex::platform::WaitHandle* wait_handle = nullptr;

  switch (type) {
    case ObjectType::kEvent: {
      ev = &std::get<EventObject>(object.GetData());
      const bool is_manual = ev->manual_reset.load(std::memory_order_relaxed);
      const u64 st = ev->sync_state.load(std::memory_order_acquire);

      // Fast path 1: already-signaled manual-reset event requires no wait-queue registration or
      // host mutex. Consumes nothing, so a guest looping on it is polling: feed spin-wait backoff.
      if (is_manual && (st & EventObject::kDefSignaled) != 0) {
        KernelThread::CheckStop();
        KernelThread::WriteKernelTime();
        NoteFeederIfAudioEvent(*ev);
        if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
          return X_STATUS_USER_APC;
        }
        NoteGuestPoll();
        return X_STATUS_SUCCESS;
      }

      // Fast path 2: uncontended already-signaled auto-reset event. Claim exclusively and reset
      // the host event directly, avoiding host WaitRegistration allocations and multi-mutex waits.
      if (!is_manual &&
          (st & (EventObject::kDefSignaled | EventObject::kWaiterMask | EventObject::kClaiming)) ==
              EventObject::kDefSignaled) {
        KernelThread::CheckStop();
        KernelThread::WriteKernelTime();
        NoteFeederIfAudioEvent(*ev);
        if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
          return X_STATUS_USER_APC;
        }
        rex::platform::Event* host = ev->event.get();
        u64 claimed = 0;
        if (host && ev->TryClaimAutoReset(st, claimed)) {
          host->Reset();
          ev->FinishClaimAutoReset(claimed);
          return X_STATUS_SUCCESS;
        }
      }

      wait_handle = ev->event.get();
      if (!wait_handle) {
        return X_STATUS_SUCCESS;
      }
      break;
    }
    case ObjectType::kSemaphore: {
      sem = &std::get<SemaphoreObject>(object.GetData());
      wait_handle = sem->semaphore.get();
      if (!wait_handle) {
        return X_STATUS_SUCCESS;
      }
      break;
    }
    case ObjectType::kNotifyListener: {
      auto& nl = std::get<NotifyListenerObject>(object.GetData());
      if (nl.HasPending()) {
        KernelThread::CheckStop();
        KernelThread::WriteKernelTime();
        if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
          return X_STATUS_USER_APC;
        }
        NoteGuestPoll();
        return X_STATUS_SUCCESS;
      }
      wait_handle = nl.wait_handle.get();
      if (!wait_handle) {
        return X_STATUS_SUCCESS;
      }
      if (opt_timeout != nullptr && *opt_timeout == 0 && !nl.HasPending()) {
        KernelThread::CheckStop();
        KernelThread::WriteKernelTime();
        if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
          return X_STATUS_USER_APC;
        }
        rex::platform::MaybeYield();
        NoteGuestPoll();
        return X_STATUS_TIMEOUT;
      }
      break;
    }
    case ObjectType::kMutant: {
      mutant = &std::get<MutantObject>(object.GetData());
      wait_handle = mutant->mutant.get();
      if (!wait_handle) {
        return X_STATUS_SUCCESS;
      }
      break;
    }
    case ObjectType::kTimer: {
      wait_handle = std::get<TimerObject>(object.GetData()).timer.get();
      if (!wait_handle) {
        return X_STATUS_SUCCESS;
      }
      break;
    }
    case ObjectType::kFile: {
      wait_handle = std::get<FileObject>(object.GetData()).async_event.get();
      if (!wait_handle) {
        return X_STATUS_SUCCESS;
      }
      break;
    }
    case ObjectType::kThread: {
      thread_pin = runtime.GetThreadRegistry().Find(std::get<ThreadRef>(object.GetData()).thread_id);
      wait_handle = thread_pin ? thread_pin->GetThread() : nullptr;
      if (!wait_handle) {
        return X_STATUS_SUCCESS;
      }
      break;
    }
    default:
      return X_STATUS_SUCCESS;
  }

  const auto timeout = TimeoutOf(opt_timeout);
  KernelThread::CheckStop();
  KernelThread::WriteKernelTime();
  if (ev) {
    NoteFeederIfAudioEvent(*ev);
  } else if (sem) {
    NoteFeederIfAudioSemaphore(*sem);
  }

  // Fast path 3: zero-timeout poll on a definitely-unsignaled event or empty semaphore.
  if (timeout.count() == 0) {
    const bool definitely_unsignaled =
        (ev && (ev->sync_state.load(std::memory_order_seq_cst) &
                (EventObject::kMaybeSignaled | EventObject::kDefSignaled |
                 EventObject::kClaiming)) == 0) ||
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
          return rex::platform::Wait(wait_handle, true, left);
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
  if (ev) {
    NoteFeederIfAudioEvent(*ev);
  } else if (sem) {
    NoteFeederIfAudioSemaphore(*sem);
  }
  KernelThread::CheckStop();
  const X_STATUS status = MapResult(result, timeout);
  // Same as fast path 1 when the event was only maybe-signaled; a wait that really blocked starts
  // a new run in the spin tracker, so it never backs off.
  if (status == X_STATUS_SUCCESS && ev && ev->manual_reset.load(std::memory_order_relaxed)) {
    NoteGuestPoll();
  }
  if ((status == X_STATUS_SUCCESS || status == X_STATUS_ABANDONED_WAIT_0) && mutant &&
      mutant->OnAcquired(wait_handle)) {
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
  const size_t count = objects.size();
  if (count == 1) {
    return Wait(runtime, objects[0], wait_reason, processor_mode, alertable, opt_timeout);
  }

  const bool zero_timeout_hint = (opt_timeout != nullptr && *opt_timeout == 0);

  // Pre-scan fast paths before building handle/target arrays or computing scaled timeouts.
  if (count > 0) {
    if (wait_type) {
      // WaitAny fast path: already-signaled manual/auto-reset event or notify listener, or
      // zero-timeout poll when all objects are definitely unsignaled.
      bool all_earlier_unsignaled = true;
      bool scan_complete = true;
      for (size_t i = 0; i < count; ++i) {
        switch (objects[i].GetType()) {
          case ObjectType::kEvent: {
            auto& ev = std::get<EventObject>(objects[i].GetData());
            const bool is_manual = ev.manual_reset.load(std::memory_order_relaxed);
            const u64 st = ev.sync_state.load(zero_timeout_hint ? std::memory_order_seq_cst
                                                                : std::memory_order_acquire);
            if (is_manual && (st & EventObject::kDefSignaled) != 0) {
              KernelThread::CheckStop();
              KernelThread::WriteKernelTime();
              NoteFeederIfAudioSpan(objects);
              if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
                return X_STATUS_USER_APC;
              }
              NoteGuestPoll();  // consumes nothing, like the single-object fast path
              return static_cast<X_STATUS>(i);
            }
            if (!is_manual && all_earlier_unsignaled &&
                (st & (EventObject::kDefSignaled | EventObject::kWaiterMask |
                       EventObject::kClaiming)) == EventObject::kDefSignaled) {
              KernelThread::CheckStop();
              KernelThread::WriteKernelTime();
              NoteFeederIfAudioSpan(objects);
              if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
                return X_STATUS_USER_APC;
              }
              rex::platform::Event* host = ev.event.get();
              u64 claimed = 0;
              if (host && ev.TryClaimAutoReset(st, claimed)) {
                host->Reset();
                ev.FinishClaimAutoReset(claimed);
                return static_cast<X_STATUS>(i);
              }
              all_earlier_unsignaled = false;
            } else if ((st & (EventObject::kMaybeSignaled | EventObject::kDefSignaled |
                              EventObject::kClaiming)) != 0) {
              all_earlier_unsignaled = false;
            }
            break;
          }
          case ObjectType::kSemaphore: {
            if (all_earlier_unsignaled) {
              auto& sem = std::get<SemaphoreObject>(objects[i].GetData());
              if ((sem.sync_state.load(std::memory_order_seq_cst) &
                   SemaphoreObject::kMaybePositive) != 0) {
                all_earlier_unsignaled = false;
              }
            }
            break;
          }
          case ObjectType::kNotifyListener: {
            auto& nl = std::get<NotifyListenerObject>(objects[i].GetData());
            if (nl.HasPending()) {
              KernelThread::CheckStop();
              KernelThread::WriteKernelTime();
              NoteFeederIfAudioSpan(objects);
              if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
                return X_STATUS_USER_APC;
              }
              NoteGuestPoll();
              return static_cast<X_STATUS>(i);
            }
            break;
          }
          case ObjectType::kMutant: {
            if (!std::get<MutantObject>(objects[i].GetData()).mutant) {
              scan_complete = false;
            } else {
              all_earlier_unsignaled = false;
            }
            break;
          }
          case ObjectType::kTimer: {
            if (!std::get<TimerObject>(objects[i].GetData()).timer) {
              scan_complete = false;
            } else {
              all_earlier_unsignaled = false;
            }
            break;
          }
          case ObjectType::kFile: {
            if (!std::get<FileObject>(objects[i].GetData()).async_event) {
              scan_complete = false;
            } else {
              all_earlier_unsignaled = false;
            }
            break;
          }
          default:
            // kThread or non-waitable types may be idle (null handle) and satisfy WaitAny at index i.
            scan_complete = false;
            break;
        }
        if (!scan_complete) {
          break;
        }
      }
      if (scan_complete && zero_timeout_hint && all_earlier_unsignaled) {
        KernelThread::CheckStop();
        KernelThread::WriteKernelTime();
        NoteFeederIfAudioSpan(objects);
        if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
          return X_STATUS_USER_APC;
        }
        rex::platform::MaybeYield();
        NoteGuestPoll();
        return X_STATUS_TIMEOUT;
      }
    } else {
      // WaitAll fast path: all objects are already-signaled non-consuming (manual-reset events /
      // pending notify listeners / idle), or zero-timeout poll with any object definitely unsignaled.
      bool all_definitely_signaled = true;
      bool any_definitely_unsignaled = false;
      bool any_waitable = false;
      for (size_t i = 0; i < count; ++i) {
        switch (objects[i].GetType()) {
          case ObjectType::kEvent: {
            any_waitable = true;
            auto& ev = std::get<EventObject>(objects[i].GetData());
            const bool is_manual = ev.manual_reset.load(std::memory_order_relaxed);
            const u64 st = ev.sync_state.load(zero_timeout_hint ? std::memory_order_seq_cst
                                                                : std::memory_order_acquire);
            if (!is_manual || (st & EventObject::kDefSignaled) == 0) {
              all_definitely_signaled = false;
              if ((st & (EventObject::kMaybeSignaled | EventObject::kDefSignaled |
                         EventObject::kClaiming)) == 0) {
                any_definitely_unsignaled = true;
              }
            }
            break;
          }
          case ObjectType::kSemaphore: {
            any_waitable = true;
            all_definitely_signaled = false;
            if (zero_timeout_hint) {
              auto& sem = std::get<SemaphoreObject>(objects[i].GetData());
              if ((sem.sync_state.load(std::memory_order_seq_cst) &
                   SemaphoreObject::kMaybePositive) == 0) {
                any_definitely_unsignaled = true;
              }
            }
            break;
          }
          case ObjectType::kNotifyListener: {
            any_waitable = true;
            auto& nl = std::get<NotifyListenerObject>(objects[i].GetData());
            if (!nl.HasPending()) {
              all_definitely_signaled = false;
              any_definitely_unsignaled = true;
            }
            break;
          }
          case ObjectType::kMutant:
          case ObjectType::kTimer:
          case ObjectType::kFile:
          case ObjectType::kThread:
            any_waitable = true;
            all_definitely_signaled = false;
            break;
          default:
            // Non-waitable types have no host wait handle and are trivially satisfied in WaitAll.
            break;
        }
      }
      if (all_definitely_signaled) {
        if (!any_waitable) {
          return X_STATUS_SUCCESS;
        }
        KernelThread::CheckStop();
        KernelThread::WriteKernelTime();
        NoteFeederIfAudioSpan(objects);
        if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
          return X_STATUS_USER_APC;
        }
        NoteGuestPoll();
        return X_STATUS_SUCCESS;
      }
      if (zero_timeout_hint && any_definitely_unsignaled) {
        KernelThread::CheckStop();
        KernelThread::WriteKernelTime();
        NoteFeederIfAudioSpan(objects);
        if (alertable && KernelThread::GetCallingThread()->HasPendingAPCs()) {
          return X_STATUS_USER_APC;
        }
        rex::platform::MaybeYield();
        NoteGuestPoll();
        return X_STATUS_TIMEOUT;
      }
    }
  }

  constexpr size_t kInlineWaitCount = 16;
  const bool use_inline = count <= kInlineWaitCount;

  // Stack storage without constructing/destroying 16 ThreadPin shared_ptrs in the common case.
  rex::platform::WaitHandle* inline_handles[kInlineWaitCount];
  rex::platform::WaitHandle* inline_target_handles[kInlineWaitCount];
  MutantObject* inline_mutants[kInlineWaitCount];
  std::vector<rex::platform::WaitHandle*> heap_handles;
  std::vector<rex::platform::WaitHandle*> heap_target_handles;
  std::vector<MutantObject*> heap_mutants;
  std::vector<ThreadPin> pinned_threads;
  bool has_mutants = false;

  if (!use_inline) {
    heap_handles.reserve(count);
    heap_target_handles.resize(count, nullptr);
    heap_mutants.resize(count, nullptr);
  }
  rex::platform::WaitHandle** target_handles =
      use_inline ? inline_target_handles : heap_target_handles.data();
  MutantObject** target_mutants = use_inline ? inline_mutants : heap_mutants.data();
  size_t wait_handle_count = 0;

  size_t idle_index = count;
  for (size_t i = 0; i < count; ++i) {
    rex::platform::WaitHandle* handle = nullptr;
    MutantObject* mutant = nullptr;
    switch (objects[i].GetType()) {
      case ObjectType::kEvent:
        handle = std::get<EventObject>(objects[i].GetData()).event.get();
        break;
      case ObjectType::kSemaphore:
        handle = std::get<SemaphoreObject>(objects[i].GetData()).semaphore.get();
        break;
      case ObjectType::kMutant:
        mutant = &std::get<MutantObject>(objects[i].GetData());
        handle = mutant->mutant.get();
        has_mutants = true;
        break;
      case ObjectType::kTimer:
        handle = std::get<TimerObject>(objects[i].GetData()).timer.get();
        break;
      case ObjectType::kNotifyListener:
        handle = std::get<NotifyListenerObject>(objects[i].GetData()).wait_handle.get();
        break;
      case ObjectType::kFile:
        handle = std::get<FileObject>(objects[i].GetData()).async_event.get();
        break;
      case ObjectType::kThread: {
        ThreadPin pin =
            runtime.GetThreadRegistry().Find(std::get<ThreadRef>(objects[i].GetData()).thread_id);
        handle = pin ? pin->GetThread() : nullptr;
        if (pin) {
          pinned_threads.push_back(std::move(pin));
        }
        break;
      }
      default:
        break;
    }
    target_handles[i] = handle;
    target_mutants[i] = mutant;
    if (!handle) {
      idle_index = std::min(idle_index, i);
    } else if (wait_type ? idle_index == count : true) {
      if (use_inline) {
        inline_handles[wait_handle_count++] = handle;
      } else {
        heap_handles.push_back(handle);
        ++wait_handle_count;
      }
    }
  }
  rex::platform::WaitHandle** wait_handles =
      use_inline ? inline_handles : heap_handles.data();

  if (!wait_type && wait_handle_count == 0) {
    return X_STATUS_SUCCESS;
  }
  const auto timeout = TimeoutOf(opt_timeout);
  KernelThread::CheckStop();
  KernelThread::WriteKernelTime();
  NoteFeederIfAudioSpan(objects);

  // Track active_waiters and observed epochs on all EventObjects and SemaphoreObjects.
  struct EventWaitEntry {
    EventObject* ev;
    u64 observed;
    size_t obj_index;
  };
  struct SemWaitEntry {
    SemaphoreObject* sem;
    u32 observed;
  };
  EventWaitEntry inline_events[kInlineWaitCount];
  std::vector<EventWaitEntry> heap_events;
  size_t event_count = 0;

  SemWaitEntry inline_sems[kInlineWaitCount];
  std::vector<SemWaitEntry> heap_sems;
  size_t sem_count = 0;

  for (size_t i = 0; i < count; ++i) {
    const ObjectType t = objects[i].GetType();
    if (t == ObjectType::kEvent) {
      auto* ev = &std::get<EventObject>(objects[i].GetData());
      const u64 obs = ev->EnterWait(ev->manual_reset.load(std::memory_order_relaxed));
      if (event_count < kInlineWaitCount) {
        inline_events[event_count++] = {ev, obs, i};
      } else {
        heap_events.push_back({ev, obs, i});
      }
    } else if (t == ObjectType::kSemaphore) {
      auto* sem = &std::get<SemaphoreObject>(objects[i].GetData());
      const u32 obs = sem->sync_state.load(std::memory_order_seq_cst);
      if (sem_count < kInlineWaitCount) {
        inline_sems[sem_count++] = {sem, obs};
      } else {
        heap_sems.push_back({sem, obs});
      }
    }
  }
  struct MultiEventWaiterCleanup {
    EventWaitEntry* inline_evs;
    size_t inline_count;
    std::vector<EventWaitEntry>& heap_evs;
    ~MultiEventWaiterCleanup() noexcept {
      for (size_t i = 0; i < inline_count; ++i) {
        inline_evs[i].ev->LeaveWait();
      }
      for (const EventWaitEntry& entry : heap_evs) {
        entry.ev->LeaveWait();
      }
    }
  } multi_cleanup{inline_events, event_count, heap_events};

  auto note_all_events_unsignaled = [&] {
    for (size_t i = 0; i < event_count; ++i) {
      inline_events[i].ev->NoteWaitUnsignaled(inline_events[i].observed);
    }
    for (const EventWaitEntry& entry : heap_events) {
      entry.ev->NoteWaitUnsignaled(entry.observed);
    }
  };
  auto note_all_sems_timed_out = [&] {
    for (size_t i = 0; i < sem_count; ++i) {
      inline_sems[i].sem->NoteWaitTimedOut(inline_sems[i].observed);
    }
    for (const SemWaitEntry& entry : heap_sems) {
      entry.sem->NoteWaitTimedOut(entry.observed);
    }
  };
  auto note_auto_event_consumed = [&](size_t obj_index) {
    for (size_t i = 0; i < event_count; ++i) {
      if (inline_events[i].obj_index == obj_index) {
        if (!inline_events[i].ev->manual_reset.load(std::memory_order_relaxed)) {
          inline_events[i].ev->NoteWaitUnsignaled(inline_events[i].observed);
        }
        return;
      }
    }
    for (const EventWaitEntry& entry : heap_events) {
      if (entry.obj_index == obj_index) {
        if (!entry.ev->manual_reset.load(std::memory_order_relaxed)) {
          entry.ev->NoteWaitUnsignaled(entry.observed);
        }
        return;
      }
    }
  };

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
    if (result.first == rex::platform::WaitResult::kTimeout) {
      note_all_events_unsignaled();
      note_all_sems_timed_out();
    } else if (result.first == rex::platform::WaitResult::kSuccess &&
               objects[result.second].GetType() == ObjectType::kEvent) {
      note_auto_event_consumed(result.second);
    }
    NoteFeederIfAudioSpan(objects);
    KernelThread::CheckStop();
    switch (result.first) {
      case rex::platform::WaitResult::kSuccess:
        if (objects[result.second].GetType() == ObjectType::kEvent &&
            std::get<EventObject>(objects[result.second].GetData())
                .manual_reset.load(std::memory_order_relaxed)) {
          NoteGuestPoll();  // as in the single-object wait
        }
        if (has_mutants && target_mutants[result.second] &&
            target_mutants[result.second]->OnAcquired(target_handles[result.second])) {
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
        if (has_mutants && target_mutants[result.second]) {
          (void)target_mutants[result.second]->OnAcquired(target_handles[result.second]);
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
  if (result == rex::platform::WaitResult::kSuccess) {
    for (size_t i = 0; i < event_count; ++i) {
      if (!inline_events[i].ev->manual_reset.load(std::memory_order_relaxed)) {
        inline_events[i].ev->NoteWaitUnsignaled(inline_events[i].observed);
      }
    }
    for (const EventWaitEntry& entry : heap_events) {
      if (!entry.ev->manual_reset.load(std::memory_order_relaxed)) {
        entry.ev->NoteWaitUnsignaled(entry.observed);
      }
    }
  }
  NoteFeederIfAudioSpan(objects);
  KernelThread::CheckStop();
  switch (result) {
    case rex::platform::WaitResult::kSuccess: {
      bool abandoned = false;
      if (has_mutants) {
        for (size_t i = 0; i < count; ++i) {
          if (target_mutants[i] && target_mutants[i]->OnAcquired(target_handles[i])) {
            abandoned = true;
          }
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
      if (has_mutants) {
        for (size_t i = 0; i < count; ++i) {
          if (target_mutants[i]) {
            (void)target_mutants[i]->OnAcquired(target_handles[i]);
          }
        }
      }
      return X_STATUS_ABANDONED_WAIT_0;
  }
}

}  // namespace rex::kernel
