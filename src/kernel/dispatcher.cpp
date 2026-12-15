/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "kernel/dispatcher.h"
#include "kernel/overlapped.h"
#include "kernel/thread_wait.h"
#include "kernel/guest_stack.h"

#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <vector>

#include <rex/assert.h>
#include <rex/kernel/types/thread.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/ppc/seh.h>
#include <rex/platform/thread.h>
#include <rex/platform/timer.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/types/list.h>
#include <rex/kernel/object/event_object.h>
#include <rex/kernel/types/io.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/utility.h>
#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

constexpr u32 kDeferredOverlappedDelayMillis = 100;
constexpr u32 kDPCStackSize = 64 * 1024;
constexpr u32 kDPCStackTopReserve = 0x100;
constexpr u32 kDPCListEntryOffset = 4;

thread_local u32 t_interrupt_depth = 0;
thread_local bool t_draining = false;

u32 ExtendedError(const CompletionOptions& options) {
  return options.extended_error.value_or(options.result);
}

u32 Length(const CompletionOptions& options) {
  return options.length.value_or(options.result ? 0xFFFFFFFF : 0);
}

}  // namespace

void EnterInterrupt() {
  ++t_interrupt_depth;
}

bool LeaveInterrupt() {
  return --t_interrupt_depth == 0;
}

Dispatcher::Dispatcher(TitleRuntime& runtime) : runtime_(runtime) {
  auto* memory = StateOf(runtime).GetAddressSpace();
  dpc_list_head_ = memory->SystemHeapAlloc(sizeof(X_LIST_ENTRY));
  kernel::InitializeListHead(memory->TranslateVirtual<X_LIST_ENTRY*>(dpc_list_head_),
                             dpc_list_head_);
}

Dispatcher::~Dispatcher() {
  FreeGuestStack(*StateOf(runtime_).GetAddressSpace(), dpc_stack_base_);
  if (dpc_list_head_) {
    StateOf(runtime_).GetAddressSpace()->SystemHeapFree(dpc_list_head_);
  }
}

void Dispatcher::CompleteOverlappedEx(u32 overlapped, X_RESULT result, u32 extended_error,
                                      u32 length) {
  auto ptr = StateOf(runtime_).GetAddressSpace()->TranslateVirtual(overlapped);
  rex::kernel::PublishOverlapped([&] {
    XOverlappedSetExtendedError(ptr, extended_error);
    XOverlappedSetLength(ptr, length);
    XOverlappedSetResult(ptr, result);
    // A call with a completion routine reports through the APC alone; its event stays unsignaled.
    X_HANDLE event_handle = XOverlappedGetEvent(ptr);
    if (event_handle && !XOverlappedGetCompletionRoutine(ptr)) {
      auto ev = runtime_.GetObjectTable().Get<EventObject>(event_handle);
      REX_ASSERT(static_cast<bool>(ev));
      if (ev) {
        ev->Set();
      }
    }
  });
  if (XOverlappedGetCompletionRoutine(ptr)) {
    X_HANDLE thread_handle = XOverlappedGetContext(ptr);
    auto thread = runtime_.GetThreadRegistry().FindByHandle(thread_handle);
    if (thread) {
      u32 routine = XOverlappedGetCompletionRoutine(ptr);
      thread->EnqueueAPC(routine, result, length, overlapped);
    }
  }
}

void Dispatcher::Publish(rex::MoveOnlyFunction<void()> publish) {
  rex::kernel::PublishOverlapped(publish);
}

u32 Dispatcher::Observe(rex::MoveOnlyFunction<u32()> observe) {
  return rex::kernel::ObserveOverlapped(observe);
}

void Dispatcher::Complete(u32 overlapped, const CompletionOptions& options) {
  auto ptr = StateOf(runtime_).GetAddressSpace()->TranslateVirtual(overlapped);
  XOverlappedSetContext(ptr, KernelThread::GetCurrentThreadHandle());
  CompleteOverlappedEx(overlapped, options.result, ExtendedError(options), Length(options));
}

void Dispatcher::CompleteDeferred(u32 overlapped, rex::MoveOnlyFunction<void()> work,
                                  const CompletionOptions& options,
                                  rex::MoveOnlyFunction<void()> pre,
                                  rex::MoveOnlyFunction<void()> post) {
  CompleteDeferred(
      overlapped,
      [work = std::move(work), options]() mutable {
        work();
        return options;
      },
      std::move(pre), std::move(post));
}

void Dispatcher::CompleteDeferred(u32 overlapped, rex::MoveOnlyFunction<CompletionOptions()> work,
                                  rex::MoveOnlyFunction<void()> pre,
                                  rex::MoveOnlyFunction<void()> post) {
  REXSYS_DEBUG("CompleteDeferred: queuing for overlapped {:08X}", overlapped);
  auto ptr = StateOf(runtime_).GetAddressSpace()->TranslateVirtual(overlapped);
  XOverlappedSetResult(ptr, X_ERROR_IO_PENDING);
  // The console clears the caller's event when an asynchronous call starts; an OVERLAPPED reused with its
  // event still set would otherwise wake its waiter at once while the result still says pending.
  if (X_HANDLE event_handle = XOverlappedGetEvent(ptr)) {
    if (auto ev = runtime_.GetObjectTable().Get<EventObject>(event_handle)) {
      ev->Reset();
    }
  }
  XOverlappedSetContext(ptr, KernelThread::GetCurrentThreadHandle());
  // The delay runs from the call, not from when the single dispatch thread gets to it: calls queued
  // back to back used to complete one 100 ms step apart (N calls = N x 100 ms of loading).
  const auto due = std::chrono::steady_clock::now() + std::chrono::milliseconds(kDeferredOverlappedDelayMillis);
  std::lock_guard lock(dispatch_mutex_);
  dispatch_queue_.push_back([this, work = std::move(work), overlapped, pre = std::move(pre),
                             post = std::move(post), due]() mutable {
    REXSYS_DEBUG("Deferred overlapped {:08X}: running pre", overlapped);
    if (pre) {
      pre();
    }
    const auto left = due - std::chrono::steady_clock::now();
    if (left > std::chrono::steady_clock::duration::zero()) {
      REXSYS_DEBUG("Deferred overlapped {:08X}: sleeping until due", overlapped);
      rex::platform::SleepFor(std::chrono::ceil<std::chrono::milliseconds>(left));
    }
    REXSYS_DEBUG("Deferred overlapped {:08X}: running completion", overlapped);
    const CompletionOptions options = work();
    REXSYS_DEBUG("Deferred overlapped {:08X}: completing with result {:08X}", overlapped,
                 options.result);
    CompleteOverlappedEx(overlapped, options.result, ExtendedError(options), Length(options));
    if (post) {
      REXSYS_DEBUG("Deferred overlapped {:08X}: running post", overlapped);
      post();
    }
  });
  dispatch_cond_.notify_all();
}

Dispatcher::DPCImpersonationScope Dispatcher::BeginDPCImpersonation(X_KPCR& pcr) {
  DPCImpersonationScope scope;
  scope.previous_irql = pcr.current_irql;
  pcr.current_irql = kIRQLDispatch;
  pcr.prcb_data.dpc_active = 1;
  return scope;
}

void Dispatcher::EndDPCImpersonation(X_KPCR& pcr, const DPCImpersonationScope& scope) {
  pcr.prcb_data.dpc_active = 0;
  pcr.current_irql = scope.previous_irql;
}

bool Dispatcher::Queue(u32 dpc, u32 arg1, u32 arg2) {
  auto* memory = StateOf(runtime_).GetAddressSpace();
  std::lock_guard lock(dpc_mutex_);
  auto* object = memory->TranslateVirtual<X_KDPC*>(dpc);
  if (object->inserted_number) {
    return false;
  }
  object->inserted_number = 1;
  object->arg1 = arg1;
  object->arg2 = arg2;
  kernel::InsertTailList(dpc_list_head_, dpc + kDPCListEntryOffset, memory);
  dpc_queue_empty_.store(false, std::memory_order_seq_cst);
  return true;
}

bool Dispatcher::Remove(u32 dpc) {
  auto* memory = StateOf(runtime_).GetAddressSpace();
  std::lock_guard lock(dpc_mutex_);
  auto* object = memory->TranslateVirtual<X_KDPC*>(dpc);
  if (!object->inserted_number) {
    return false;
  }
  kernel::RemoveEntryList(&object->list_entry, memory);
  object->inserted_number = 0;
  auto* head = memory->TranslateVirtual<X_LIST_ENTRY*>(dpc_list_head_);
  if (kernel::IsListEmpty(head, memory)) {
    dpc_queue_empty_.store(true, std::memory_order_release);
  }
  return true;
}

bool Dispatcher::HasQueuedDPCs() {
  auto* memory = StateOf(runtime_).GetAddressSpace();
  std::lock_guard lock(dpc_mutex_);
  const bool empty =
      kernel::IsListEmpty(memory->TranslateVirtual<X_LIST_ENTRY*>(dpc_list_head_), memory);
  dpc_queue_empty_.store(empty, std::memory_order_release);
  return !empty;
}

std::optional<Dispatcher::QueuedDPC> Dispatcher::PopDPC() {
  auto* memory = StateOf(runtime_).GetAddressSpace();
  std::lock_guard lock(dpc_mutex_);
  auto* head = memory->TranslateVirtual<X_LIST_ENTRY*>(dpc_list_head_);
  if (kernel::IsListEmpty(head, memory)) {
    dpc_queue_empty_.store(true, std::memory_order_release);
    return std::nullopt;
  }
  const u32 address = kernel::RemoveHeadList(head, memory) - kDPCListEntryOffset;
  auto* object = memory->TranslateVirtual<X_KDPC*>(address);
  object->inserted_number = 0;
  if (kernel::IsListEmpty(head, memory)) {
    dpc_queue_empty_.store(true, std::memory_order_release);
  }
  return QueuedDPC{address, object->routine, object->context, object->arg1, object->arg2};
}

void Dispatcher::RunQueuedDPCs(ThreadState& state) {
  auto* ctx = state.GetContext();
  auto& pcr = *StateOf(runtime_).GetAddressSpace()->TranslateVirtual<X_KPCR*>(
      static_cast<u32>(ctx->r13.u64));
  auto* functions = StateOf(runtime_).GetFunctionDispatcher();
  const DPCImpersonationScope scope = BeginDPCImpersonation(pcr);
  while (const std::optional<QueuedDPC> dpc = PopDPC()) {
    const u64 saved_r1 = ctx->r1.u64;
    ctx->r1.u64 = dpc_stack_top_;
    u64 args[] = {dpc->address, dpc->context, dpc->arg1, dpc->arg2};
    functions->ExecuteTrap(&state, dpc->routine, args, rex::CountOf(args));
    ctx->r1.u64 = saved_r1;
  }
  EndDPCImpersonation(pcr, scope);
}

void Dispatcher::Drain() {
  if (dpc_queue_empty_.load(std::memory_order_acquire)) [[likely]] {
    return;
  }
  ThreadState* state = ThreadState::Get();
  if (!state || !state->GetContext()->r13.u64 || !dpc_stack_top_ || t_interrupt_depth ||
      t_draining) {
    return;
  }
  while (!dpc_queue_empty_.load(std::memory_order_seq_cst)) {
    bool expected = false;
    if (!draining_.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
      return;
    }
    t_draining = true;
    RunQueuedDPCs(*state);
    t_draining = false;
    draining_.store(false, std::memory_order_seq_cst);
  }
}

void Dispatcher::Post(rex::MoveOnlyFunction<void()> work) {
  {
    std::lock_guard lock(dispatch_mutex_);
    dispatch_queue_.push_back(std::move(work));
  }
  dispatch_cond_.notify_all();
}

void Dispatcher::PostDrain() {
  Post([this] { Drain(); });
}

bool Dispatcher::IsDispatchThread() const {
  if (!dispatch_thread_) {
    return false;
  }
  KernelThread* self = KernelThread::TryGetCallingThread();
  return self && self->GetHandle() == dispatch_thread_;
}

bool Dispatcher::IsRunning() const {
  return dispatch_thread_running_.load();
}

ThreadPin Dispatcher::FindThread() const {
  return dispatch_thread_ ? runtime_.GetThreadRegistry().FindByHandle(dispatch_thread_)
                          : ThreadPin{};
}

bool Dispatcher::TrackTimerExpiry(std::weak_ptr<rex::platform::TimerQueueWaitItem> expiry) {
  std::lock_guard lock(expiry_mutex_);
  if (expiries_stopped_) {
    return false;
  }
  std::erase_if(timer_expiries_, [](const auto& item) { return item.expired(); });
  timer_expiries_.push_back(std::move(expiry));
  return true;
}

void Dispatcher::DispatchTimerExpiry(u64 generation,
                                     const std::function<void(void*)>& callback) {
  std::lock_guard lock(timer_callback_mutex_);
  if (generation == TimerGeneration()) callback(nullptr);
}

bool Dispatcher::TryAbandonForRewind() {
  std::vector<std::weak_ptr<rex::platform::TimerQueueWaitItem>> old_timers;
  std::deque<rex::MoveOnlyFunction<void()>> old_work;
  {
    // Timer callbacks may enqueue dispatch work. Use the same order and never wait
    // for a lock that may be owned by a suspended title thread.
    std::unique_lock callback(timer_callback_mutex_, std::try_to_lock);
    if (!callback) return false;
    // The load checks the DPC list after the title's threads are detached for good.
    std::unique_lock dpc(dpc_mutex_, std::try_to_lock);
    if (!dpc) return false;
    std::unique_lock dispatch(dispatch_mutex_, std::try_to_lock);
    if (!dispatch || dispatch_busy_ || draining_.load(std::memory_order_acquire)) return false;
    std::unique_lock expiry(expiry_mutex_, std::try_to_lock);
    if (!expiry) return false;
    timer_generation_.fetch_add(1, std::memory_order_acq_rel);
    // Restored guest memory may repopulate dpc_list_head_; force the next Drain to inspect it.
    dpc_queue_empty_.store(false, std::memory_order_release);
    old_timers.swap(timer_expiries_);
    old_work.swap(dispatch_queue_);
  }
  // Never wait for a timer callback with the dispatch or callback locks held.
  for (const auto& expiry : old_timers) {
    if (auto item = expiry.lock()) item->Disarm();
  }
  return true;
}

void Dispatcher::Start() {
  if (dispatch_thread_running_) {
    return;
  }
  {
    std::lock_guard lock(expiry_mutex_);
    expiries_stopped_ = false;
  }
  if (!dpc_stack_base_) {
    if (Result<GuestStack> stack =
            AllocateGuestStack(*StateOf(runtime_).GetAddressSpace(), kDPCStackSize, 0, false)) {
      dpc_stack_base_ = stack->alloc_base;
      dpc_stack_top_ = stack->base - kDPCStackTopReserve;
    } else {
      REXSYS_ERROR("Unable to allocate the DPC stack");
    }
  }
  dispatch_thread_running_ = true;
  auto thread = std::make_unique<KernelThread>(runtime_, 128 * 1024, 0, [this]() {
    std::unique_lock lock(dispatch_mutex_);
    for (;;) {
      dispatch_cond_.wait(lock,
                          [this] { return !dispatch_queue_.empty() || !dispatch_thread_running_; });
      if (!dispatch_thread_running_) {
        break;
      }
      auto fn = std::move(dispatch_queue_.front());
      dispatch_queue_.pop_front();
      dispatch_busy_ = true;
      REXSYS_DEV("Dispatch thread processing queued item ({} remaining)", dispatch_queue_.size());
      lock.unlock();
      try {
        fn();
      } catch (const rex::ThreadStop&) {
        throw;
      } catch (const std::exception& e) {
        REXSYS_FATAL("Dispatch thread: deferred completion threw '{}'", e.what());
      } catch (...) {
        REXSYS_FATAL("Dispatch thread: deferred completion threw non-std exception");
      }
      REXSYS_DEV("Dispatch thread completed item");
      lock.lock();
      dispatch_busy_ = false;
    }
    return 0;
  });
  thread->SetName("Kernel Dispatch");
  Result<X_HANDLE> launched = runtime_.GetThreadRegistry().Launch(std::move(thread));
  if (!launched) {
    dispatch_thread_running_ = false;
    dispatch_thread_ = 0;
    REXSYS_FATAL("Failed to create kernel dispatch thread (status {:#x})", ToXStatus(launched));
  }
  dispatch_thread_ = *launched;
}

void Dispatcher::RequestStop() {
  if (!dispatch_thread_running_) {
    return;
  }
  {
    std::lock_guard lock(dispatch_mutex_);
    dispatch_thread_running_ = false;
  }
  dispatch_cond_.notify_all();
  if (ThreadPin thread = runtime_.GetThreadRegistry().FindByHandle(dispatch_thread_)) {
    thread->RequestStop();
  }
}

void Dispatcher::Stop(std::chrono::milliseconds interval) {
  {
    std::lock_guard lock(expiry_mutex_);
    expiries_stopped_ = true;
    for (const auto& expiry : timer_expiries_) {
      if (auto item = expiry.lock()) {
        item->Disarm();
      }
    }
    timer_expiries_.clear();
  }
  if (dispatch_thread_) {
    RequestStop();
    if (ThreadPin thread = runtime_.GetThreadRegistry().FindByHandle(dispatch_thread_)) {
      std::vector<ThreadPin> threads;
      threads.push_back(std::move(thread));
      WaitForThreadsToStop(threads, interval, [interval](const ThreadPin&) {
        REXSYS_WARN("Kernel Dispatch thread still running after {} ms", interval.count());
      });
    }
    CloseOwned(runtime_.GetObjectTable(), dispatch_thread_);
    dispatch_thread_ = 0;
    std::lock_guard lock(dispatch_mutex_);
    dispatch_queue_.clear();
  }
}

}  // namespace rex::kernel
