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

#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <utility>

#include <format>

#include <rex/chrono.h>
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/types/list.h>
#include <rex/kernel/types/thread.h>
#include <rex/types.h>
#include <rex/math.h>
#include <rex/ppc/context.h>
#include <rex/ppc/call.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/ppc/seh.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/xboxkrnl.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/savepoint.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>
#include <rex/ppc/vec128.h>
#include <rex/utility.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/thread_audio.h>
#include "kernel/delay_observer.h"
#include "kernel/thread_spin.h"
#include "kernel/thread_registry.h"
#include "kernel/guest_stack.h"
#include "kernel/settings_access.h"
#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

thread_local std::unique_ptr<rex::platform::Thread> t_exiting_thread;
thread_local KernelThread* t_current_thread = nullptr;

KernelThread* GetBoundCurrentThread() noexcept {
  return t_current_thread;
}

}  // namespace

KernelThread::KernelThread(TitleRuntime& runtime, u32 stack_size, u32 xapi_thread_startup,
                           u32 start_address, u32 start_context, u32 creation_flags,
                           bool guest_thread, bool main_thread, u32 title_process)
    : guest_thread_(guest_thread),
      main_thread_(main_thread),
      runtime_(&runtime),
      memory_(StateOf(runtime).GetAddressSpace()) {
  creation_params_.stack_size = stack_size;
  creation_params_.xapi_thread_startup = xapi_thread_startup;
  creation_params_.start_address = start_address;
  creation_params_.start_context = start_context;

  // Bits 24..29 hold the processor mask and bit 0 creates suspended.
  creation_params_.creation_flags = creation_flags;
  creation_params_.title_process = title_process;
}

KernelThread::KernelThread(TitleRuntime& runtime, u32 stack_size, u32 creation_flags,
                           rex::MoveOnlyFunction<int()> host_fn)
    : KernelThread(runtime, stack_size, 0, 0, 0, creation_flags, false) {
  host_fn_ = std::move(host_fn);
}

KernelThread::~KernelThread() {
  if (main_fiber_) {
    main_fiber_->Destroy();
    main_fiber_ = nullptr;
  }

  if (thread_ && thread_.get() == rex::platform::Thread::GetCallingThread()) {
    t_exiting_thread = std::move(thread_);
  }
  thread_.reset();

  memory_->SystemHeapFree(scratch_address_);
  FreeStack();
  memory_->SystemHeapFree(pcr_address_);
  FreeObjectBlock(memory_, guest_object_ptr_);
}

void KernelThread::SetGuestObject(u32 address) {
  guest_object_ptr_ = address;
  kthread_ = address ? memory_->TranslateVirtual<X_KTHREAD*>(address) : nullptr;
}

u32 KernelThread::GetProcessAddress() const {
  return creation_params_.title_process ? creation_params_.title_process
                                        : StateOf(*runtime_).GetProcessInfoBlockAddress();
}

bool KernelThread::IsInThread() {
  return GetBoundCurrentThread() != nullptr;
}

bool KernelThread::IsInThread(const KernelThread* other) {
  return GetBoundCurrentThread() == other;
}

KernelThread* KernelThread::TryGetCallingThread() noexcept {
  return GetBoundCurrentThread();
}

KernelThread* KernelThread::GetCallingThread() {
  KernelThread* thread = GetBoundCurrentThread();
  if (!thread) [[unlikely]] {
    REX_ASSERT_ALWAYS("Attempting to use kernel APIs from a non-kernel thread");
  }
  return thread;
}

void KernelThread::CheckStop() {
  KernelThread* self = GetBoundCurrentThread();
  if (!self || self->exiting_.load(std::memory_order_relaxed) ||
      !self->running_.load(std::memory_order_relaxed)) [[unlikely]] {
    return;
  }
  if (self->suspend_deferred_.load(std::memory_order_relaxed)) [[unlikely]] {
    self->TakeDeferredSuspend();
  }
  if (self->ShouldStop()) [[unlikely]] {
    throw rex::ThreadStop{self->stop_exit_code_.load(std::memory_order_acquire)};
  }
}

bool KernelThread::IsStopPending() {
  KernelThread* self = GetBoundCurrentThread();
  return self && !self->exiting_.load(std::memory_order_relaxed) &&
         self->running_.load(std::memory_order_relaxed) && self->ShouldStop();
}

bool KernelThread::ShouldStop() const {
  return thread_state_->IsStopRequested() ||
         (IsGuestThread() && StateOf(GetRuntime()).IsTerminatingTitle());
}

void KernelThread::ThrowStop() {
  throw rex::ThreadStop{GetCallingThread()->stop_exit_code_.load(std::memory_order_acquire)};
}

#if defined(__APPLE__)
extern "C" u64 rex_sp_park(void* parked);  // savepoint_quiesce_mac.cpp
#endif

bool KernelThread::ForceStop() {
  rex::platform::Thread* thread = nullptr;
  {
    std::lock_guard lock(stop_mutex_);
    thread = thread_.get();
  }
  if (!thread) {
    return false;
  }
  while (GetSuspendCount() > 0 && Resume() == X_STATUS_SUCCESS) {}
  // A restored thread can sit in the platform's suspend wait while its guest count is zero.
  while (thread->Resume()) {}
  const auto in_code = [](u64 pc, void* context) {
    const auto* thread = static_cast<KernelThread*>(context);
    if (thread->exiting_ || !thread->thread_state_->IsStopRequested()) {
      return false;
    }
#if defined(__APPLE__)
    // A restored thread still spinning in its park frame carries unwind info too.
    const u64 park = reinterpret_cast<u64>(&rex_sp_park);
    if (pc >= park && pc < park + 0x100) {
      return true;
    }
#endif
    return rex::ppc::IsRecompiledCode(pc);
  };
  return thread->Redirect(in_code, this, &ThrowStop);
}

void KernelThread::SleepFor(std::chrono::microseconds duration) {
  if (!GetBoundCurrentThread()) {
    rex::platform::SleepFor(duration);
    return;
  }
  const auto deadline = std::chrono::steady_clock::now() + duration;
  CheckStop();
  for (auto left = duration; left.count() > 0;
       left = std::chrono::duration_cast<std::chrono::microseconds>(
           deadline - std::chrono::steady_clock::now())) {
    (void)rex::platform::AlertableSleep(left);
    CheckStop();
  }
}

void KernelThread::RequestStop(i32 exit_code) {
  stop_exit_code_.store(exit_code, std::memory_order_release);
  {
    std::lock_guard lock(stop_mutex_);
    stop_requested_ = true;
    if (thread_state_) {
      thread_state_->RequestStop();
    }
    if (thread_) {
      thread_->QueueUserCallback([] {});
    }
  }
  { std::lock_guard lock(suspend_mutex_); }
  suspend_cv_.notify_all();
  WakeGuestPolls();
}

u32 KernelThread::GetCurrentThreadHandle() {
  KernelThread* thread = KernelThread::GetCallingThread();
  return thread->GetHandle();
}

u32 KernelThread::GetLastError() {
  return GetGuestObject<X_KTHREAD>()->last_error;
}

void KernelThread::SetLastError(u32 error_code) {
  GetGuestObject<X_KTHREAD>()->last_error = error_code;
}

void KernelThread::SetName(const std::string_view name) {
  std::lock_guard<std::mutex> lock(thread_lock_);
  thread_name_ = std::format("{} ({:08X})", name, GetHandle());
  crash_name_length_.store(0, std::memory_order_release);
  const auto end =
      std::ranges::copy(std::string_view(thread_name_).substr(0, crash_name_.size() - 1),
                        crash_name_.begin())
          .out;
  crash_name_length_.store(static_cast<u8>(end - crash_name_.begin()), std::memory_order_release);

  if (thread_) {
    thread_->SetName(thread_name_);
    EnterAudioClassIfListed();
  }
}

namespace {
// Host threads that produce sound. SetName stores the name with the handle appended
// ("Audio Worker (F8000014)"), so the prefix is compared.
bool IsHostAudioThread(std::string_view name) {
  return name.starts_with("Audio Worker");
}
}  // namespace

void KernelThread::EnterAudioClassIfListed() {
  if (!guest_thread_ || audio_class_ || !thread_) {
    return;
  }
  if (!rex::thread::NameMatchesPrefixList(thread_name_,
                                          GetRuntimeSettings().audio_guest_threads.Get())) {
    return;
  }
  audio_class_ = true;
  REXSYS_INFO("{}: guest audio thread, {}", thread_name_,
              rex::thread::SetThreadAudioPriority(GetRuntimeSettings().audio_thread_policy.Get(),
                                                  thread_.get()));
}

void KernelThread::InitializeGuestObject() {
  auto kthread = GetGuestObject<X_KTHREAD>();
  u32 guest_ptr = GetGuestObject();

  // Dispatch header type 6 is a thread object.
  kthread->header.type = 6;
  kthread->header.wait_list_flink = guest_ptr + offsetof(X_DISPATCH_HEADER, wait_list_flink);
  kthread->header.wait_list_blink = kthread->header.wait_list_flink;
  kthread->suspend_count = (creation_params_.creation_flags & kXCreateSuspended) ? 1 : 0;

  kthread->unk_10 = guest_ptr + 0x010;
  kthread->unk_14 = guest_ptr + 0x010;

  kernel::InitializeListHead(&kthread->wait_timeout_block.wait_list_entry, GetAddressSpace());
  kthread->wait_timeout_block.thread = guest_ptr;
  kthread->wait_timeout_block.object = guest_ptr + 0x18;
  kthread->wait_timeout_block.wait_result_xstatus = 0x0100;
  kthread->wait_timeout_block.wait_type = 0x0201;

  kthread->stack_base = stack_base_;
  kthread->stack_limit = stack_limit_;
  kthread->stack_kernel = stack_base_ - 240;
  kthread->tls_address = tls_dynamic_address_;
  kthread->thread_state = 0;

  kthread->apc_lists[0].Initialize(GetAddressSpace());
  kthread->apc_lists[1].Initialize(GetAddressSpace());

  u32 process_ptr = GetProcessAddress();
  kthread->process = process_ptr;
  kthread->may_queue_apcs = 1;

  u32 kpcrb = pcr_address_ + offsetof(X_KPCR, prcb_data);
  kthread->prcb = kpcrb;
  kthread->prcb_alias = kpcrb;

  auto* ctx = thread_state_->GetContext();

  if (process_ptr) {
    auto target_process = GetAddressSpace()->TranslateVirtual<X_KPROCESS*>(process_ptr);
    kthread->process_type = target_process->process_type;
    kthread->process_type_dup = target_process->process_type;

    auto old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(*GetAddressSpace(), ctx,
                                                          &target_process->thread_list_spinlock);
    kernel::InsertTailList(&target_process->thread_list, &kthread->process_threads,
                           GetAddressSpace());
    target_process->thread_count = target_process->thread_count + 1;
    kernel::xboxkrnl::KeKfReleaseSpinLock(*GetAddressSpace(), ctx,
                                          &target_process->thread_list_spinlock, old_irql);
  } else {
    kthread->process_type = kXProcTypeUser;
    kthread->process_type_dup = kXProcTypeUser;
  }

  kthread->msr_mask = 0xFDFFD7FF;
  // current_cpu is set by SetActiveCPU.
  kthread->stack_alloc_base = stack_base_;
  kthread->create_time = Clock::QueryGuestSystemTime();

  kernel::InitializeListHead(&kthread->timer_list, GetAddressSpace());

  kthread->thread_id = thread_id_;
  kthread->start_address = creation_params_.start_address;

  kernel::InitializeListHead(&kthread->unk_154, GetAddressSpace());

  kthread->last_error = 0;
  kthread->creation_flags = creation_params_.creation_flags;
  kthread->unk_17c = 1;
}

void KernelThread::FreeStack() {
  if (!stack_alloc_base_) {
    return;
  }
  const u32 globals_address = StateOf(*runtime_).GetKernelGlobals();
  KernelThread* caller = GetBoundCurrentThread();
  KernelThread* owner = caller ? caller : this;
  auto* lock =
      globals_address
          ? &GetAddressSpace()->TranslateVirtual<KernelGuestGlobals*>(globals_address)->tls_lock
          : nullptr;
  if (lock && owner->thread_state_) {
    const bool change_irql = caller != nullptr;
    auto* ctx = owner->thread_state_->GetContext();
    const auto old_irql =
        kernel::xboxkrnl::KeKfAcquireSpinLock(*GetAddressSpace(), ctx, lock, change_irql);
    tls_slot_count_.store(0, std::memory_order_release);
    kernel::xboxkrnl::KeKfReleaseSpinLock(*GetAddressSpace(), ctx, lock, old_irql, change_irql);
  } else {
    tls_slot_count_.store(0, std::memory_order_release);
  }
  FreeGuestStack(*GetAddressSpace(), stack_alloc_base_);
  stack_alloc_base_ = 0;
  stack_base_ = 0;
  stack_limit_ = 0;
}

/**
 * Allocates the stack, TLS and thread state block and creates the suspended host thread.
 *
 * The thread state block is the X_KPCR that r13 points at.
 *
 * @return X_STATUS_SUCCESS, or an error status when allocation or thread creation fails.
 */
X_STATUS KernelThread::Create() {
  const u32 process_address = GetProcessAddress();
  const auto* process =
      process_address ? GetAddressSpace()->TranslateVirtual<const X_KPROCESS*>(process_address)
                      : nullptr;
  const u32 guest_default = process ? static_cast<u32>(process->kernel_stack_size) : 0;
  const u32 data_size = process ? rex::RoundUp(static_cast<u32>(process->tls_data_size), 4u) : 0;
  const u32 slot_count =
      process ? static_cast<u32>(process->tls_slot_size) / 4 : ResolveTLSSlotCount(0);
  const u32 tls_size = data_size + slot_count * 4;
  const u32 stack_size =
      ResolveGuestStackSize(creation_params_.stack_size, guest_default, kMinimumThreadStackSize);
  Result<GuestStack> stack =
      AllocateGuestStack(*GetAddressSpace(), stack_size, tls_size, guest_thread_);
  if (!stack) {
    return X_STATUS_NO_MEMORY;
  }
  stack_alloc_base_ = stack->alloc_base;
  stack_limit_ = stack->limit;
  stack_base_ = stack->base;

  scratch_size_ = kScratchBlockSize;
  scratch_address_ = memory_->SystemHeapAlloc(scratch_size_);
  if (!scratch_address_) {
    REXSYS_WARN("Unable to allocate thread scratch block");
    return X_STATUS_NO_MEMORY;
  }
  apc_pool_free_mask_.store((u32{1} << kApcPoolSlots) - 1, std::memory_order_release);

  tls_static_address_ = stack_base_;
  tls_dynamic_address_ = stack_base_ + data_size;
  tls_dynamic_host_ = memory_->TranslateVirtual(tls_dynamic_address_);
  memory_->Fill(tls_static_address_, tls_size, 0);
  if (process && process->tls_raw_data_size) {
    memory_->Copy(tls_static_address_, process->tls_static_data_address,
                  std::min(static_cast<u32>(process->tls_raw_data_size), data_size));
  }
  tls_slot_count_.store(slot_count, std::memory_order_release);

  pcr_address_ = memory_->SystemHeapAlloc(0x2D8);
  if (!pcr_address_) {
    REXSYS_WARN("Unable to allocate thread state block");
    return X_STATUS_NO_MEMORY;
  }

  {
    std::lock_guard lock(stop_mutex_);
    thread_state_.emplace(thread_id_, stack_base_, pcr_address_, memory_, runtime_);
    if (stop_requested_ || (IsGuestThread() && StateOf(*runtime_).IsTerminatingTitle())) {
      thread_state_->RequestStop();
    }
  }

  const u32 root_frame = stack_base_ - rex::ppc::kLinkageSize;
  GetAddressSpace()->Fill(root_frame, rex::ppc::kLinkageSize, 0);
  thread_state_->GetContext()->r1.u64 = root_frame;

  REXSYS_DEV("KernelThread{:08X} ({:X}) Stack: {:08X}-{:08X}", GetHandle(), thread_id_,
             stack_limit_, stack_base_);

  const u8 processor_mask = static_cast<u8>(creation_params_.creation_flags >> 24);
  u8 cpu_index = 0;
  if (KernelThread* creator = GetBoundCurrentThread(); creator && creator->IsGuestThread()) {
    cpu_index = creator->GetActiveCPU();
  }
  if (processor_mask && !(processor_mask & ~0x3Fu)) {
    cpu_index = static_cast<u8>(std::bit_width(processor_mask) - 1);
  }

  InitializeGuestObject();

  X_KPCR* pcr = GetAddressSpace()->TranslateVirtual<X_KPCR*>(pcr_address_);

  pcr->tls_ptr = tls_static_address_;
  pcr->pcr_ptr = pcr_address_;
  pcr->prcb_data.current_thread = GetGuestObject();
  pcr->prcb = pcr_address_ + offsetof(X_KPCR, prcb_data);
  pcr->host_stash = reinterpret_cast<u64>(thread_state_->GetContext());
  pcr->current_irql = 0;

  pcr->stack_base_ptr = stack_base_;
  pcr->stack_end_ptr = stack_limit_;

  pcr->prcb_data.dpc_active = 0;

  // The thread owns itself until it exits.
  {
    IObjectTable& table = runtime_->GetObjectTable();
    ObjectPin self = table.GetByAddress(guest_object_ptr_);
    if (!self) {
      REXSYS_ERROR("KernelThread{:08X}: its object is not in the table", handle_);
      return X_STATUS_INVALID_HANDLE;
    }
    if (auto referenced = table.Reference(self); !referenced) {
      REXSYS_ERROR("KernelThread{:08X}: cannot take the self reference, {}", handle_,
                   referenced.error().message);
      return ToXStatus(referenced);
    }
  }

  return CreateHostThread(cpu_index);
}

X_STATUS KernelThread::CreateHostThread(u8 cpu_index) {
  rex::platform::Thread::CreationParameters params;
  params.stack_size = 16_MiB;
  params.create_suspended = true;
  auto thread = rex::platform::Thread::Create(params, [this]() {
    if (abandoned_.load(std::memory_order_acquire)) {
      return;
    }
    rex::InitializeSEHThread();
    kernel::ThreadState::Bind(&*thread_state_);

    rex::platform::SetCallerThreadID(GetHandle());

    // Under thread_lock_: a guest SetName on another thread rewrites thread_name_ and the host
    // thread name at the same time (double free of the name string).
    std::string thread_name;
    {
      std::lock_guard<std::mutex> lock(thread_lock_);
      thread_name = thread_name_;
      thread_->SetName(thread_name);
    }
    if (!guest_thread_ && IsHostAudioThread(thread_name)) {
      REXSYS_INFO("{}: {}", thread_name,
                  rex::thread::SetThreadAudioPriority(
                      GetRuntimeSettings().audio_thread_policy.Get()));
    }

    REX_PROFILE_THREAD(thread_name.c_str());
    REX_PERF_INC("active_threads");

    t_current_thread = this;
    running_.store(true, std::memory_order_release);
    int exit_code = 0;
    try {
      if (restore_park_) {
        main_fiber_ = rex::platform::Fiber::ConvertCurrentThread();
        exit_code = restore_park_(*this);
      } else {
        if (guest_thread_) {
          savepoint::NoteGuestThreadStart(thread_id_);
        }
        exit_code = Execute();
      }
    } catch (const rex::ThreadStop& stop) {
      exit_code = stop.exit_code;
    }
#if !REX_PLATFORM_WIN32
    rex::platform::GetSEHThreadState().top = nullptr;
#endif
    REX_PERF_ADD("active_threads", -1);
    Finish(exit_code);
  });
  {
    std::lock_guard lock(stop_mutex_);
    thread_ = std::move(thread);
  }

  if (!thread_) {
    ReleaseReference();
    REXSYS_FAIL(X_STATUS_NO_MEMORY, "CreateThread failed");
  }

  if (thread_name_.empty()) {
    SetName(std::format("XThread{:04X}", thread_->GetSystemID()));
  }

  {
    // A guest thread named before it was created enters the audio class now; the creation-flag
    // priority hint below would take it back out, so it is skipped for such a thread.
    std::lock_guard<std::mutex> lock(thread_lock_);
    EnterAudioClassIfListed();
    if ((creation_params_.creation_flags & 0x60) && !audio_class_) {
      thread_->SetPriority(creation_params_.creation_flags & 0x20 ? 1 : 0);
    }
  }

  SetActiveCPU(cpu_index);

  return X_STATUS_SUCCESS;
}

KernelThread::SaveRecord KernelThread::GetSaveRecord() const {
  SaveRecord record;
  record.thread_id = thread_id_;
  record.handle = handle_;
  record.guest_object = guest_object_ptr_;
  record.params = creation_params_;
  record.scratch_address = scratch_address_;
  record.scratch_size = scratch_size_;
  record.tls_static_address = tls_static_address_;
  record.tls_dynamic_address = tls_dynamic_address_;
  record.tls_slot_count = tls_slot_count_.load(std::memory_order_acquire);
  record.pcr_address = pcr_address_;
  record.stack_alloc_base = stack_alloc_base_;
  record.stack_base = stack_base_;
  record.stack_limit = stack_limit_;
  record.main_thread = main_thread_;
  record.priority = priority_;
  record.name = GetName();
  return record;
}

std::unique_ptr<KernelThread> KernelThread::FromSaveRecord(
    TitleRuntime& runtime, const SaveRecord& record,
    std::function<int(KernelThread&)> park) {
  auto thread = std::unique_ptr<KernelThread>(new KernelThread(
      runtime, record.params.stack_size, record.params.xapi_thread_startup,
      record.params.start_address, record.params.start_context, record.params.creation_flags,
      true, record.main_thread, record.params.title_process));
  thread->thread_id_ = record.thread_id;
  thread->handle_ = record.handle;
  thread->SetGuestObject(record.guest_object);
  thread->scratch_address_ = record.scratch_address;
  thread->scratch_size_ = record.scratch_size;
  thread->tls_static_address_ = record.tls_static_address;
  thread->tls_dynamic_address_ = record.tls_dynamic_address;
  thread->tls_dynamic_host_ = record.tls_dynamic_address
                                  ? thread->memory_->TranslateVirtual(record.tls_dynamic_address)
                                  : nullptr;
  thread->tls_slot_count_.store(record.tls_slot_count, std::memory_order_release);
  thread->pcr_address_ = record.pcr_address;
  thread->stack_alloc_base_ = record.stack_alloc_base;
  thread->stack_base_ = record.stack_base;
  thread->stack_limit_ = record.stack_limit;
  thread->priority_ = record.priority;
  thread->thread_name_ = record.name;
  thread->restore_park_ = std::move(park);
  return thread;
}

X_STATUS KernelThread::CreateRestored() {
  {
    std::lock_guard lock(stop_mutex_);
    thread_state_.emplace(thread_id_, stack_base_, pcr_address_, memory_, runtime_);
    if (!restore_park_) {
      thread_state_->GetContext()->r1.u64 = stack_base_ - rex::ppc::kLinkageSize;
    }
  }
  // Reclaim inline APC pool slots not currently queued in the restored guest APC lists.
  if (scratch_address_ && scratch_size_ >= kScratchBlockSize && kthread_) {
    u32 free_mask = (u32{1} << kApcPoolSlots) - 1;
    const u32 pool_begin = scratch_address_ + kScratchArgsSize;
    const u32 pool_end = pool_begin + kApcPoolSlots * XAPC::kSize;
    for (int mode = 0; mode < 2; ++mode) {
      for (auto&& apc : kthread_->apc_lists[mode].IterateForward(memory_)) {
        const u32 apc_ptr = memory_->HostToGuestVirtual(&apc);
        if (apc_ptr >= pool_begin && apc_ptr < pool_end &&
            (apc_ptr - pool_begin) % XAPC::kSize == 0) {
          free_mask &= ~(u32{1} << ((apc_ptr - pool_begin) / XAPC::kSize));
        }
      }
    }
    apc_pool_free_mask_.store(free_mask, std::memory_order_release);
  }
  // The register file moved: the restored PCR still points at the saved process's one.
  memory_->TranslateVirtual<X_KPCR*>(pcr_address_)->host_stash =
      reinterpret_cast<u64>(thread_state_->GetContext());
  return CreateHostThread(0);
}

void KernelThread::Start() {
  if ((creation_params_.creation_flags & kXCreateSuspended) == 0) {
    thread_->Resume();
  }
}

void KernelThread::Abandon() {
  abandoned_.store(true, std::memory_order_release);
  thread_->Resume();
  rex::platform::Wait(thread_.get(), false, std::chrono::milliseconds::max());
  WriteExitState(X_STATUS_PROCESS_IS_TERMINATING);
}

namespace {
void WriteKernelTimeNow(KernelThread* self) {
  self->GetGuestObject<X_KTHREAD>()->kernel_time =
      static_cast<u32>(rex::platform::GetCurrentThreadCPUTime().count());
}
}  // namespace

void KernelThread::WriteKernelTime() {
  KernelThread* self = GetBoundCurrentThread();
  if (!self || !self->guest_object_ptr_) {
    return;
  }
  // X_KTHREAD::kernel_time has 1 ms resolution, so querying host CPU time more than once per ms
  // per thread cannot advance it and only burns Mach thread_info() traps on hot waits and yields.
  constexpr i64 kRefreshIntervalNs = 1'000'000;
  thread_local KernelThread* t_last_thread = nullptr;
  thread_local i64 t_last_write_ns = 0;
  const i64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
  if (t_last_thread == self && now_ns - t_last_write_ns < kRefreshIntervalNs) {
    return;
  }
  t_last_thread = self;
  t_last_write_ns = now_ns;
  WriteKernelTimeNow(self);
}

void KernelThread::WriteExitState(u32 exit_code) {
  auto* thread = GetGuestObject<X_KTHREAD>();
  thread->terminated = 1;
  thread->thread_state = kKThreadStateTerminated;
  if (IsInThread(this)) {
    WriteKernelTimeNow(this);
  }
  thread->exit_time = Clock::QueryGuestSystemTime();
  thread->exit_status = exit_code;
  thread->header.signal_state = 1;
  const u32 process_address = thread->process;
  if (!process_address) {
    return;
  }
  KernelThread* caller = GetBoundCurrentThread();
  const bool change_irql = caller != nullptr;
  auto* ctx = (caller ? caller : this)->GetThreadState()->GetContext();
  auto* process = GetAddressSpace()->TranslateVirtual<X_KPROCESS*>(process_address);
  const auto old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(
      *GetAddressSpace(), ctx, &process->thread_list_spinlock, change_irql);
  kernel::RemoveEntryList(&thread->process_threads, GetAddressSpace());
  process->thread_count = process->thread_count - 1;
  kernel::xboxkrnl::KeKfReleaseSpinLock(*GetAddressSpace(), ctx, &process->thread_list_spinlock,
                                        old_irql, change_irql);
}

void KernelThread::Exit(int exit_code) {
  REX_ASSERT(KernelThread::GetCallingThread() == this);
  throw rex::ThreadStop{exit_code};
}

void KernelThread::Finish(int exit_code) {
  rex::thread::ReleaseAudioFeeder();
  thread_state_->ClearStop();
  const auto& title = StateOf(*runtime_);
  const bool retiring = IsGuestThread() && title.IsRetiringGuestThreads();
  if (!retiring && !host_fn_ && !title.IsTerminatingTitle()) {
    try {
      CallThreadNotifyRoutines(false);
    } catch (const rex::ThreadStop& stop) {
      REXSYS_DEBUG("KernelThread{:08X} exited with code {} inside a thread notify routine",
                   GetHandle(), stop.exit_code);
    }
  }
  exiting_.store(true, std::memory_order_release);

  if (!retiring) {
    GetGuestObject<X_KTHREAD>()->terminated = 1;
    RundownAPCs();
    WriteExitState(static_cast<u32>(exit_code));
    FreeStack();
  }
  if (main_fiber_) {
    main_fiber_->Destroy();
    main_fiber_ = nullptr;
  }
  ReleaseSelf();
}

void KernelThread::ReleaseSelf() {
  if (released_.exchange(true)) {
    return;
  }
  ThreadRegistry* registry = registry_;
  running_.store(false, std::memory_order_release);
  if (IsInThread(this)) {
    t_current_thread = nullptr;
  }
  registry->MarkExited(*this);
  ReleaseReference();
}

void KernelThread::ReleaseReference() {
  log::NoThrow(log::system, [this] {
    IObjectTable& table = runtime_->GetObjectTable();
    ObjectPin self = table.GetByAddress(guest_object_ptr_);
    if (!self) {
      REXSYS_WARN("KernelThread{:08X}: its object has left the table", handle_);
      return;
    }
    if (auto released = table.Dereference(self); !released) {
      REXSYS_WARN("KernelThread{:08X}: the self reference was not released, {}", handle_,
                  released.error().message);
    }
  });
}

int KernelThread::Execute() {
  REXSYS_DEV("Execute thid {} (handle={:08X}, '{}', native={:08X})", thread_id_, GetHandle(),
             thread_name_, thread_->GetSystemID());

  thread_state_->GetContext()->fpscr.InitHost();
  CheckStop();

  if (host_fn_) {
    return host_fn_();
  }

  DeliverAPCs();
  CallThreadNotifyRoutines(true);

  const bool has_startup = creation_params_.xapi_thread_startup != 0;
  const u32 address =
      has_startup ? creation_params_.xapi_thread_startup : creation_params_.start_address;
  const bool want_exit_code = !has_startup;

  TitleRuntime* runtime = runtime_;
  auto* dispatcher = StateOf(*runtime).GetFunctionDispatcher();
  if (!dispatcher) {
    REXSYS_ERROR("KernelThread::Execute - Runtime not initialized");
    return 0;
  }

  PPCFunc* func = dispatcher->GetFunction(address);
  if (!func) {
    REXSYS_ERROR("KernelThread::Execute - No function registered at {:08X}", address);
    return 0;
  }

  auto* ctx = thread_state_->GetContext();
  u8* base = memory_->GetVirtualMembase();

  if (has_startup) {
    ctx->r3.u64 = creation_params_.start_address;
    ctx->r4.u64 = creation_params_.start_context;
  } else {
    ctx->r3.u64 = creation_params_.start_context;
  }

  // Windows requires the thread to be a fiber before CreateFiber.
  main_fiber_ = rex::platform::Fiber::ConvertCurrentThread();

  REXSYS_DEV("KernelThread::Execute - Calling function at {:08X}", address);
  const u32 root_r1 = rex::ppc::OpenCallFrame(*ctx, base, 0);
  func(*ctx, base);
  ctx->r1.u64 = root_r1;

  const int exit_code = static_cast<int>(ctx->r3.u32);

  return want_exit_code ? exit_code : 0;
}

void KernelThread::EnterCriticalRegion() {
  kthread_->apc_disable_count--;
}

void KernelThread::LeaveCriticalRegion() {
  // APCs are not delivered here when the count reaches 0 because they could fire in the wrong
  // context; the next alertable wait delivers them.
  ++kthread_->apc_disable_count;
}

u32 KernelThread::AllocAPCBlock() {
  u32 mask = apc_pool_free_mask_.load(std::memory_order_acquire);
  while (mask != 0) {
    const u32 bit = static_cast<u32>(std::countr_zero(mask));
    if (apc_pool_free_mask_.compare_exchange_weak(
            mask, mask & ~(u32{1} << bit), std::memory_order_acq_rel, std::memory_order_acquire)) {
      return scratch_address_ + kScratchArgsSize + bit * XAPC::kSize;
    }
  }
  return memory_->SystemHeapAlloc(XAPC::kSize);
}

void KernelThread::FreeAPCBlock(u32 apc_ptr) {
  if (scratch_address_ && scratch_size_ >= kScratchBlockSize) {
    const u32 pool_begin = scratch_address_ + kScratchArgsSize;
    const u32 pool_end = pool_begin + kApcPoolSlots * XAPC::kSize;
    if (apc_ptr >= pool_begin && apc_ptr < pool_end) {
      const u32 slot = (apc_ptr - pool_begin) / XAPC::kSize;
      REX_ASSERT((apc_ptr - pool_begin) % XAPC::kSize == 0);
      apc_pool_free_mask_.fetch_or(u32{1} << slot, std::memory_order_release);
      return;
    }
  }
  memory_->SystemHeapFree(apc_ptr);
}

void KernelThread::EnqueueAPC(u32 normal_routine, u32 normal_context, u32 arg1, u32 arg2) {
  const u32 apc_ptr = AllocAPCBlock();
  if (!apc_ptr) [[unlikely]] {
    REXSYS_WARN("EnqueueAPC: allocation failed (thid={}, normal={:08X})", thread_id_,
                normal_routine);
    return;
  }
  auto* apc = memory_->TranslateVirtual<XAPC*>(apc_ptr);
  kernel::xboxkrnl::KeInitializeApc(apc, guest_object_ptr_, XAPC::kDummyKernelRoutine,
                                    XAPC::kDummyRundownRoutine, normal_routine,
                                    1 /* user APC mode */, normal_context);

  kernel::ThreadState* caller = kernel::ThreadState::Get();
  if (!caller) [[unlikely]] {
    FreeAPCBlock(apc_ptr);
    REXSYS_FATAL("EnqueueAPC called on a host thread with no bound thread state");
  }
  PPCContext* queue_ctx = caller->GetContext();

  if (!kernel::xboxkrnl::KeInsertQueueApc(*memory_, apc, arg1, arg2, 0, queue_ctx)) [[unlikely]] {
    FreeAPCBlock(apc_ptr);
    REXSYS_ERROR(
        "EnqueueAPC: queue rejected (thid={}, normal={:08X}, ctx={:08X}, arg1={:08X}, "
        "arg2={:08X})",
        thread_id_, normal_routine, normal_context, arg1, arg2);
    return;
  }
  // Wake the target thread only when another thread queues the APC; the calling thread is already
  // running and checks HasPendingAPCs() before entering any alertable wait.
  if (!IsInThread(this)) {
    thread_->QueueUserCallback([]() {});
  }
}

bool KernelThread::HasPendingAPCs() {
  auto* kthread = kthread_;
  if (kthread->apc_disable_count != 0) {
    return false;
  }
  auto* ctx = thread_state_->GetContext();
  auto old_irql =
      kernel::xboxkrnl::KeKfAcquireSpinLock(*memory_, ctx, &kthread->apc_lock, false);
  const bool pending = !kthread->apc_lists[1].empty(memory_) && kthread->apc_disable_count == 0;
  kernel::xboxkrnl::KeKfReleaseSpinLock(*memory_, ctx, &kthread->apc_lock, old_irql, false);
  return pending;
}

namespace {

struct XAPC_DISPATCH_ARGS {
  be_u32 normal_routine;
  be_u32 normal_context;
  be_u32 arg1;
  be_u32 arg2;
};
REX_STATIC_ASSERT_SIZE(XAPC_DISPATCH_ARGS, 0x10);
static_assert(offsetof(XAPC_DISPATCH_ARGS, normal_context) == 4);
static_assert(offsetof(XAPC_DISPATCH_ARGS, arg1) == 8);
static_assert(offsetof(XAPC_DISPATCH_ARGS, arg2) == 12);

}  // namespace

void KernelThread::DeliverAPCs() {
  auto* kthread = kthread_;
  if (kthread->apc_disable_count != 0) {
    return;
  }
  auto* mem = memory_;
  auto* ctx = thread_state_->GetContext();
  auto* dispatcher = StateOf(*runtime_).GetFunctionDispatcher();

  auto old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(*mem, ctx, &kthread->apc_lock);
  auto& user_apc_queue = kthread->apc_lists[1];

  while (!user_apc_queue.empty(mem) && kthread->apc_disable_count == 0) {
    REX_PERF_INC("apc_queue_depth");
    XAPC* apc = user_apc_queue.HeadObject(mem);
    const u32 apc_ptr = mem->HostToGuestVirtual(apc);

    kernel::RemoveEntryList(&apc->list_entry, mem);
    apc->enqueued = 0;

    kernel::xboxkrnl::KeKfReleaseSpinLock(*mem, ctx, &kthread->apc_lock, old_irql);

    const u32 kernel_routine = apc->kernel_routine;
    u32 normal_routine = apc->normal_routine;
    u32 normal_context = apc->normal_context;
    u32 arg1 = apc->arg1;
    u32 arg2 = apc->arg2;

    if (kernel_routine != XAPC::kDummyKernelRoutine) {
      auto* args = mem->TranslateVirtual<XAPC_DISPATCH_ARGS*>(scratch_address_);
      args->normal_routine = normal_routine;
      args->normal_context = normal_context;
      args->arg1 = arg1;
      args->arg2 = arg2;
      if (dispatcher->GetFunction(kernel_routine)) {
        u64 kernel_args[] = {apc_ptr, scratch_address_ + 0, scratch_address_ + 4,
                             scratch_address_ + 8, scratch_address_ + 12};
        dispatcher->ExecuteTrap(&*thread_state_, kernel_routine, kernel_args,
                                rex::CountOf(kernel_args));
      } else {
        REXSYS_ERROR("DeliverAPCs: kernel_routine {:08X} not found", kernel_routine);
      }
      normal_routine = args->normal_routine;
      normal_context = args->normal_context;
      arg1 = args->arg1;
      arg2 = args->arg2;
    } else {
      FreeAPCBlock(apc_ptr);
    }

    if (normal_routine) {
      if (dispatcher->GetFunction(normal_routine)) {
        u64 normal_args[] = {normal_context, arg1, arg2};
        dispatcher->ExecuteTrap(&*thread_state_, normal_routine, normal_args,
                                rex::CountOf(normal_args));
      } else {
        REXSYS_ERROR("DeliverAPCs: normal_routine {:08X} not found", normal_routine);
      }
    }

    REXSYS_DEBUG("Completed delivery of APC to {:08X} ({:08X}, {:08X}, {:08X})", normal_routine,
                 normal_context, arg1, arg2);

    old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(*mem, ctx, &kthread->apc_lock);
  }

  kernel::xboxkrnl::KeKfReleaseSpinLock(*mem, ctx, &kthread->apc_lock, old_irql);
}

void KernelThread::RundownAPCs() {
  REX_ASSERT(KernelThread::GetCallingThread() == this);
  auto* mem = memory_;
  auto* kthread = kthread_;
  auto* ctx = thread_state_->GetContext();

  for (int mode = 1; mode >= 0; --mode) {
    auto old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(*mem, ctx, &kthread->apc_lock);
    auto& apc_queue = kthread->apc_lists[mode];

    while (!apc_queue.empty(mem)) {
      XAPC* apc = apc_queue.HeadObject(mem);
      const u32 apc_ptr = mem->HostToGuestVirtual(apc);
      const bool needs_freeing = apc->kernel_routine == XAPC::kDummyKernelRoutine;

      kernel::RemoveEntryList(&apc->list_entry, mem);
      apc->enqueued = 0;

      kernel::xboxkrnl::KeKfReleaseSpinLock(*mem, ctx, &kthread->apc_lock, old_irql);

      if (apc->rundown_routine == XAPC::kDummyRundownRoutine) {
      } else if (apc->rundown_routine) {
        auto* dispatcher = StateOf(*runtime_).GetFunctionDispatcher();
        if (dispatcher->GetFunction(apc->rundown_routine)) {
          u64 rundown_args[] = {apc_ptr};
          dispatcher->Execute(&*thread_state_, apc->rundown_routine, rundown_args,
                              rex::CountOf(rundown_args));
        } else {
          REXSYS_WARN("RundownAPCs: rundown_routine {:08X} not found",
                      static_cast<u32>(apc->rundown_routine));
        }
      }

      if (needs_freeing) {
        FreeAPCBlock(apc_ptr);
      }

      old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(*mem, ctx, &kthread->apc_lock);
    }
    kernel::xboxkrnl::KeKfReleaseSpinLock(*mem, ctx, &kthread->apc_lock, old_irql);
  }
}

void KernelThread::CallThreadNotifyRoutines(bool create) {
  auto* dispatcher = StateOf(*runtime_).GetFunctionDispatcher();
  for (const u32 notification : registry_->GetThreadNotifications()) {
    const u32 routine =
        memory_->TranslateVirtual<X_THREAD_NOTIFICATION*>(notification)->notify_routine;
    u64 args[] = {create ? 1u : 0u};
    dispatcher->ExecuteTrap(&*thread_state_, routine, args, rex::CountOf(args));
  }
}

i32 KernelThread::GetHostPriority() {
  return thread_->GetPriority();
}

void KernelThread::SetPriority(i32 increment) {
  priority_ = increment;

  auto kthread = GetGuestObject<X_KTHREAD>();
  kthread->priority = static_cast<u8>(std::clamp(increment, 0, 31));

  i32 target_priority = 0;
  if (increment > 0x22) {
    target_priority = rex::platform::ThreadPriority::kHighest;
  } else if (increment > 0x11) {
    target_priority = rex::platform::ThreadPriority::kAboveNormal;
  } else if (increment < -0x22) {
    target_priority = rex::platform::ThreadPriority::kLowest;
  } else if (increment < -0x11) {
    target_priority = rex::platform::ThreadPriority::kBelowNormal;
  } else {
    target_priority = rex::platform::ThreadPriority::kNormal;
  }
  if (!GetRuntimeSettings().ignore_thread_priorities.Get()) {
    thread_->SetPriority(target_priority);
  }
}

bool KernelThread::SetAffinity(u32 affinity) {
  if (!affinity || (affinity & ~0x3Fu)) {
    return false;
  }
  SetActiveCPU(static_cast<u8>(std::bit_width(affinity) - 1));
  return true;
}

u8 KernelThread::GetActiveCPU() const {
  // pcr_address_ may be unset, so read the guest KTHREAD.
  if (IsGuestThread()) {
    auto* kthread = GetAddressSpace()->TranslateVirtual<const X_KTHREAD*>(GetGuestObject());
    return kthread->current_cpu;
  }
  if (!pcr_address_) {
    return 0;
  }
  const X_KPCR& pcr = *GetAddressSpace()->TranslateVirtual<const X_KPCR*>(pcr_address_);
  return pcr.prcb_data.current_cpu;
}

void KernelThread::SetActiveCPU(u8 cpu_index) {
  // Called during thread creation, so it must not skip when the CPU is unchanged.

  REX_ASSERT(cpu_index < 6);

  if (IsGuestThread()) {
    X_KTHREAD& thread_object = *GetAddressSpace()->TranslateVirtual<X_KTHREAD*>(GetGuestObject());
    thread_object.current_cpu = cpu_index;
  }

  if (pcr_address_) {
    X_KPCR& pcr = *GetAddressSpace()->TranslateVirtual<X_KPCR*>(pcr_address_);
    pcr.prcb_data.current_cpu = cpu_index;
  }

  if (rex::platform::GetLogicalProcessorCount() >= 6) {
    if (!GetRuntimeSettings().ignore_thread_affinities.Get()) {
      thread_->SetAffinityMask(static_cast<u64>(1) << cpu_index);
    }
  } else {
    static log::OncePerKey<1> too_few_cores_once;
    REXSYS_WARN_ONCE(too_few_cores_once, 0, "Too few processor cores - scheduling will be wonky");
  }
}

u32 KernelThread::GetSuspendCount() {
  std::lock_guard lock(suspend_mutex_);
  return GetGuestObject<X_KTHREAD>()->suspend_count;
}

X_STATUS KernelThread::Resume(u32* out_suspend_count) {
  auto guest_thread = GetGuestObject<X_KTHREAD>();
  std::lock_guard lock(suspend_mutex_);
  const u8 previous = guest_thread->suspend_count;
  if (out_suspend_count) {
    *out_suspend_count = previous;
  }
  if (previous == 0) {
    return X_STATUS_SUCCESS;
  }
  guest_thread->suspend_count = static_cast<u8>(previous - 1);
  if (previous > 1) {
    return X_STATUS_SUCCESS;
  }
  // A loaded thread not yet back in its own suspend is running: SelfSuspend sees the count.
  if (suspend_deferred_.exchange(false, std::memory_order_acq_rel) || adopted_suspend_previous_ >= 0) {
    suspend_cv_.notify_all();
    return X_STATUS_SUCCESS;
  }
  return thread_->Resume() ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

X_STATUS KernelThread::Suspend(u32* out_suspend_count) {
  if (IsInThread(this)) {
    const u32 previous = SelfSuspend();
    if (out_suspend_count) {
      *out_suspend_count = previous;
    }
    return X_STATUS_SUCCESS;
  }
  auto guest_thread = GetGuestObject<X_KTHREAD>();
  std::lock_guard lock(suspend_mutex_);
  const u8 previous = guest_thread->suspend_count;
  if (out_suspend_count) {
    *out_suspend_count = previous;
  }
  if (previous == 0xFF) {
    return X_STATUS_UNSUCCESSFUL;  // NT: STATUS_SUSPEND_COUNT_EXCEEDED; a wrap to 0 would strand the park
  }
  guest_thread->suspend_count = static_cast<u8>(previous + 1);
  if (previous > 0) {
    return X_STATUS_SUCCESS;
  }
  const auto in_recompiled_code = [](u64 pc, void*) { return rex::ppc::IsRecompiledCode(pc); };
  if (thread_->SuspendIf(in_recompiled_code, nullptr)) {
    return X_STATUS_SUCCESS;
  }
  suspend_deferred_.store(true, std::memory_order_release);
  thread_->QueueUserCallback([] {});
  return X_STATUS_SUCCESS;
}

u32 KernelThread::SelfSuspend() {
  CheckStop();
  auto guest_thread = GetGuestObject<X_KTHREAD>();
  u32 previous = 0;
  {
    std::unique_lock lock(suspend_mutex_);
    if (adopted_suspend_previous_ >= 0) {
      // The count already includes this suspend; a resume since the load has taken it back.
      previous = static_cast<u32>(std::exchange(adopted_suspend_previous_, -1));
      suspend_deferred_.store(guest_thread->suspend_count != 0, std::memory_order_release);
    } else {
      previous = guest_thread->suspend_count;
      guest_thread->suspend_count = static_cast<u8>(previous + 1);
      if (previous == 0 && guest_thread->suspend_count != 0) {
        suspend_deferred_.store(true, std::memory_order_release);
      }
    }
    self_suspend_waiting_.store(true, std::memory_order_release);
    WaitForResume(lock);
    self_suspend_waiting_.store(false, std::memory_order_release);
  }
  CheckStop();
  return previous;
}

void KernelThread::AdoptSelfSuspend() {
  std::lock_guard lock(suspend_mutex_);
  adopted_suspend_previous_ = GetGuestObject<X_KTHREAD>()->suspend_count - 1;
}

void KernelThread::TakeDeferredSuspend() {
  std::unique_lock lock(suspend_mutex_);
  WaitForResume(lock);
}

void KernelThread::WaitForResume(std::unique_lock<std::mutex>& lock) {
  suspend_cv_.wait(lock, [this] {
    return !suspend_deferred_.load(std::memory_order_acquire) || thread_state_->IsStopRequested();
  });
}

namespace {

std::atomic<DelayObserver> g_delay_observer{nullptr};

void ObserveDelay(std::chrono::microseconds duration, bool alertable) {
  if (const auto observer = g_delay_observer.load(std::memory_order_acquire)) {
    observer(duration, alertable);
  }
}

}  // namespace

void SetDelayObserverForTest(DelayObserver observer) {
  g_delay_observer.store(observer, std::memory_order_release);
}

X_STATUS KernelThread::Delay([[maybe_unused]] u32 processor_mode, u32 alertable,
                             u64 interval) const {
  const auto duration = DelayFromTicks(static_cast<i64>(interval));
  static const bool kTraceDelay = std::getenv("REX_TRACE_DELAY") != nullptr;
  static const bool kDelay0Yield = std::getenv("REX_DELAY0_YIELD") != nullptr;
  if (kTraceDelay) [[unlikely]] {
    static std::atomic<u64> n{0}, total_us{0};
    total_us += static_cast<u64>(duration.count());
    if (++n % 200 == 0) {
      REXLOG_INFO("[delay-trace] {} calls, avg requested {} us, last {} us alertable={}", n.load(),
                  total_us.load() / n.load(), duration.count(), alertable);
    }
  }
  CheckStop();
  WriteKernelTime();
  if (alertable) {
    ObserveDelay(duration, true);
    rex::platform::SleepResult result;
    {
      rex::thread::GuestWaitScope in_wait;
      result = rex::platform::AlertableSleep(duration);
    }
    CheckStop();
    switch (result) {
      default:
      case rex::platform::SleepResult::kSuccess:
        return X_STATUS_SUCCESS;
      case rex::platform::SleepResult::kAlerted:
        return X_STATUS_USER_APC;
    }
  } else {
    if (duration == std::chrono::microseconds::zero()) {
      if (priority_ <= rex::platform::ThreadPriority::kBelowNormal && !kDelay0Yield) {
        rex::thread::GuestWaitScope in_wait;
        rex::platform::SleepFor(std::chrono::microseconds(100));
      } else {
        rex::platform::MaybeYield();
        NoteGuestPoll();
      }
    } else {
      rex::platform::MaybeYield();
      ObserveDelay(duration, false);
      {
        rex::thread::GuestWaitScope in_wait;
        SleepFor(duration);
      }
    }
    CheckStop();
  }

  return X_STATUS_SUCCESS;
}

}  // namespace rex::kernel
