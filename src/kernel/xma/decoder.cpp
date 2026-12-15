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
#include <bit>
#include <chrono>
#include <cstdio>

#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/apu/audio_driver.h>
#include <rex/math.h>
#include <rex/ppc/mmio.h>
#include <rex/memory/stream.h>
#include <rex/string/text.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/thread_audio.h>
#include <rex/platform/sync.h>
#include "kernel/settings_access.h"
#include <rex/setting.h>
#include <rex/settings_registry.h>

extern "C" {
#include "libavutil/log.h"
}  // extern "C"

namespace rex::kernel {

namespace {

class XmaSettings final : public SettingOwner {
 public:
  XmaSettings() : SettingOwner("xma") {}

  REX_SETTING(bool, async_decode, true,
              "Kicked XMA contexts decode on the XMA Decoder pool instead of the guest thread that "
              "kicked them; off decodes inline on the kicking thread, for A/B runs on one build");
  REX_SETTING(u32, worker_threads, 2,
              "Number of worker threads in the XMA decode pool (1 restores single-worker behavior)",
              Range{1, 4});
};

XmaSettings& GetXmaSettings() {
  static XmaSettings& settings = [] -> XmaSettings& {
    static XmaSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "xma settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

[[maybe_unused]] const bool g_xma_settings_registered = (GetXmaSettings(), true);

}  // namespace

XMADecoder::XMADecoder(kernel::FunctionDispatcher* function_dispatcher)
    : memory_(function_dispatcher->GetAddressSpace()), function_dispatcher_(function_dispatcher) {}

XMADecoder::~XMADecoder() {
  Shutdown();
}

void AVLogCallback([[maybe_unused]] void* avcl, int level, const char* fmt, va_list va) {
  if (!GetRuntimeSettings().ffmpeg_verbose.Get() && level > AV_LOG_WARNING) {
    return;
  }

  string::StringBuffer buff;
  buff.AppendVarargs(fmt, va);
  auto msg = buff.ToStringView();

  switch (level) {
    case AV_LOG_ERROR:
      REXAPU_ERROR("ffmpeg: {}", msg);
      break;
    case AV_LOG_WARNING:
      REXAPU_WARN("ffmpeg: {}", msg);
      break;
    case AV_LOG_INFO:
      REXAPU_INFO("ffmpeg: {}", msg);
      break;
    case AV_LOG_VERBOSE:
    case AV_LOG_DEBUG:
    default:
      REXAPU_DEBUG("ffmpeg: {}", msg);
      break;
  }
}

X_STATUS XMADecoder::Setup() {
  av_log_set_callback(AVLogCallback);

  rex::ppc::AttachMMIO(rex::ppc::MMIOBlock::kAPU,
                       {this, MMIOReadRegisterThunk, MMIOWriteRegisterThunk});

  context_data_first_ptr_ = GetAddressSpace()->SystemHeapAlloc(
      sizeof(XMA_CONTEXT_DATA) * kContextCount, 256, kernel::kSystemHeapPhysical);
  context_data_last_ptr_ = context_data_first_ptr_ + (sizeof(XMA_CONTEXT_DATA) * kContextCount - 1);
  register_file_[XMARegister::kContextArrayAddress] =
      GetAddressSpace()->GetPhysicalAddress(context_data_first_ptr_);

  for (size_t i = 0; i < kContextCount; ++i) {
    u32 context_ptr = context_data_first_ptr_ + i * sizeof(XMA_CONTEXT_DATA);
    XMAContext& context = contexts_[i];
    if (context.Setup(i, GetAddressSpace(), context_ptr)) {
      REX_ASSERT_ALWAYS();
    }
  }
  register_file_[XMARegister::kNextContextIndex] = 1;
  context_bitmap_.Resize(kContextCount);

  worker_count_ = std::clamp(GetXmaSettings().worker_threads.Get(), 1u, 4u);
  {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    active_workers_ = worker_count_;
    paused_workers_ = 0;
    waiting_workers_ = 0;
    pending_notifies_ = 0;
  }
  idle_workers_.store(0, std::memory_order_relaxed);
  // Set before spawning: a kick right after Setup queues for the pool, which scans on start.
  worker_loop_running_.store(true, std::memory_order_release);
  workers_.reserve(worker_count_);
  for (u32 i = 0; i < worker_count_; ++i) {
    workers_.push_back(
        rex::platform::Spawn("XMA Decoder", [this, i](const std::stop_token& stop) {
          WorkerThreadMain(stop, i);
        }));
  }

  return X_STATUS_SUCCESS;
}

void XMADecoder::WorkerThreadMain(const std::stop_token& stop, u32 worker_index) {
  const std::string policy =
      rex::thread::SetThreadAudioPriority(GetRuntimeSettings().audio_thread_policy.Get());
  if (worker_index == 0) {
    REXAPU_INFO("XMA Decoder: {} ({} worker(s))", policy, worker_count_);
    REXAPU_INFO("XMA Decoder: xma.async_decode = {}", GetXmaSettings().async_decode.Get());
  }
  u32 hint_word = worker_index % static_cast<u32>(pending_.size());
  while (!stop.stop_requested()) {
    if (paused_.load(std::memory_order_acquire)) {
      std::unique_lock<std::mutex> lock(wake_mutex_);
      if (paused_.load(std::memory_order_relaxed) && !stop.stop_requested()) {
        ++paused_workers_;
        if (paused_workers_ >= active_workers_) {
          pause_cv_.notify_all();
        }
        wake_cv_.wait(lock, [&] {
          return !paused_.load(std::memory_order_relaxed) || stop.stop_requested();
        });
        --paused_workers_;
      }
      // Kicks during the pause and a restore's enabled contexts set bits without a wake.
      continue;
    }

    const int context_id = ClaimPendingContext(hint_word);
    if (context_id >= 0) {
      WorkContext(contexts_[context_id]);
      continue;
    }

    // Pairs with MarkPending (seq_cst both sides): either HasPending() sees the new bit or
    // MarkPending sees idle_workers_ > 0 and wakes a worker under wake_mutex_. pending_notifies_
    // suppresses redundant wake syscalls across kick bursts while workers are waking up.
    std::unique_lock<std::mutex> lock(wake_mutex_);
    ++waiting_workers_;
    while (!stop.stop_requested() && !paused_.load(std::memory_order_relaxed)) {
      const u32 unnotified =
          waiting_workers_ > pending_notifies_ ? waiting_workers_ - pending_notifies_ : 0;
      idle_workers_.store(unnotified, std::memory_order_seq_cst);
      if (HasPending()) {
        break;
      }
      wake_cv_.wait(lock);
      if (pending_notifies_ > 0) {
        --pending_notifies_;
      }
    }
    --waiting_workers_;
    idle_workers_.store(
        waiting_workers_ > pending_notifies_ ? waiting_workers_ - pending_notifies_ : 0,
        std::memory_order_seq_cst);
  }
  {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    if (active_workers_ > 0) {
      --active_workers_;
    }
    if (active_workers_ == 0) {
      worker_loop_running_.store(false, std::memory_order_release);
      pause_cv_.notify_all();
    } else if (paused_.load(std::memory_order_relaxed) && paused_workers_ >= active_workers_) {
      pause_cv_.notify_all();
    }
  }
}

void XMADecoder::WorkContext(XMAContext& context) {
  if (context.Work()) {
    REX_PERF_INC("xma_frames_decoded");
  }
}

int XMADecoder::ClaimPendingContext(u32& hint_word) {
  constexpr u32 kWords = static_cast<u32>(std::tuple_size_v<decltype(pending_)>);
  for (u32 offset = 0; offset < kWords; ++offset) {
    const u32 w = (hint_word + offset) % kWords;
    u64 bits = pending_[w].load(std::memory_order_relaxed);
    while (bits != 0) {
      const u32 bit = static_cast<u32>(std::countr_zero(bits));
      const u64 mask = u64{1} << bit;
      if (pending_[w].compare_exchange_weak(bits, bits & ~mask, std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
        hint_word = w;
        return static_cast<int>(w * 64 + bit);
      }
    }
  }
  return -1;
}

void XMADecoder::WakeWorkers(u32 count) {
  u32 to_wake = 0;
  {
    // Coalesce wake notifications under wake_mutex_ so kick bursts never issue more syscalls than
    // sleeping workers.
    std::lock_guard<std::mutex> lock(wake_mutex_);
    const u32 unnotified =
        waiting_workers_ > pending_notifies_ ? waiting_workers_ - pending_notifies_ : 0;
    to_wake = std::min(unnotified, count);
    if (to_wake == 0) {
      return;
    }
    pending_notifies_ += to_wake;
    idle_workers_.store(waiting_workers_ - pending_notifies_, std::memory_order_seq_cst);
  }
  if (to_wake >= worker_count_) {
    wake_cv_.notify_all();
  } else {
    for (u32 i = 0; i < to_wake; ++i) {
      wake_cv_.notify_one();
    }
  }
}

void XMADecoder::MarkPending(u32 kick_index, u32 bits) {
  if (!bits) {
    return;
  }
  pending_[kick_index / 2].fetch_or(u64{bits} << (32 * (kick_index & 1)),
                                    std::memory_order_seq_cst);
  const u32 idle = idle_workers_.load(std::memory_order_seq_cst);
  if (idle == 0) {
    return;
  }
  const u32 kicked = static_cast<u32>(std::popcount(bits));
  WakeWorkers(std::min(idle, kicked));
}

bool XMADecoder::HasPending() const {
  for (const auto& word : pending_) {
    if (word.load(std::memory_order_seq_cst)) {
      return true;
    }
  }
  return false;
}

void XMADecoder::Shutdown() {
  rex::ppc::DetachMMIO(rex::ppc::MMIOBlock::kAPU, this);
  if (workers_.empty()) {
    return;
  }

  for (auto& worker : workers_) {
    worker.request_stop();
  }
  {
    std::unique_lock<std::mutex> lock(wake_mutex_);
    paused_.store(false, std::memory_order_release);
    wake_cv_.notify_all();
    if (!pause_cv_.wait_for(lock, std::chrono::milliseconds(2000),
                            [&] { return active_workers_ == 0; })) {
      REXAPU_WARN("XMA: Worker threads did not exit within 2s, waiting for them");
    }
  }
  for (auto& worker : workers_) {
    if (worker.joinable()) {
      worker.join();
    }
  }
  workers_.clear();
  worker_count_ = 0;

  if (context_data_first_ptr_) {
    GetAddressSpace()->SystemHeapFree(context_data_first_ptr_);
  }

  context_data_first_ptr_ = 0;
  context_data_last_ptr_ = 0;
}

int XMADecoder::GetContextID(u32 context_ptr) const {
  REX_STATIC_ASSERT_SIZE(XMA_CONTEXT_DATA, 64);
  if (context_ptr < context_data_first_ptr_ || context_ptr > context_data_last_ptr_) {
    return -1;
  }
  REX_ASSERT((context_ptr & 0x3F) == 0);
  return static_cast<int>((context_ptr - context_data_first_ptr_) >> 6);
}

u32 XMADecoder::AllocateContext() {
  size_t index = context_bitmap_.AcquireEntry();
  if (index == static_cast<size_t>(-1)) {
    return 0;
  }

  XMAContext& context = contexts_[index];
  REX_ASSERT(!context.IsAllocated());
  context.SetAllocated(true);
  return context.GetGuestPtr();
}

void XMADecoder::ReleaseContext(u32 context_ptr) {
  auto context_id = GetContextID(context_ptr);
  if (context_id < 0) {
    return;
  }

  XMAContext& context = contexts_[context_id];
  if (!context.IsAllocated()) {
    return;
  }
  context.Release();
  context_bitmap_.ReleaseEntry(context_id);
}

bool XMADecoder::BlockOnContext(u32 context_ptr, bool poll) {
  auto context_id = GetContextID(context_ptr);
  if (context_id < 0) {
    return true;
  }

  XMAContext& context = contexts_[context_id];
  if (poll) {
    // A kick the worker has not decoded yet keeps the context busy, as the hardware would.
    return !(context.IsAllocated() && context.IsEnabled()) && context.WaitIdle(true);
  }
  // Decode a kick still pending here, so the caller sees the pass the kick asked for.
  WorkContext(context);
  return context.WaitIdle(false);
}

bool XMADecoder::SignalContext(u32 base_register, u32 context_physical_address) {
  const u32 array_base = GetContextArrayAddress();
  if (context_physical_address < array_base) {
    return false;
  }
  const u32 hw_index = (context_physical_address - array_base) / sizeof(XMA_CONTEXT_DATA);
  if (hw_index >= kContextCount) {
    return false;
  }
  WriteRegister(base_register + (hw_index >> 5) * 4, std::byteswap(1u << (hw_index & 0x1F)));
  return true;
}

u32 XMADecoder::ReadRegister(u32 addr) {
  auto r = (addr & 0xFFFF) / 4;

  REX_ASSERT(r < XMARegisterFile::kRegisterCount);

  switch (r) {
    case XMARegister::kContextArrayAddress:
      break;
    case XMARegister::kCurrentContextIndex: {
      u32& current_context_index = register_file_[XMARegister::kCurrentContextIndex];
      u32& next_context_index = register_file_[XMARegister::kNextContextIndex];
      current_context_index = next_context_index;
      next_context_index = (next_context_index + 1) % kContextCount;
      break;
    }
    default:
      const auto register_info = register_file_.GetRegisterInfo(r);
      if (register_info) {
        REXAPU_WARN_ONCE(unhandled_read_once_, r, "XMA: Read from unhandled register ({:04X}, {})",
                         r, register_info->name);
      } else {
        REXAPU_WARN_ONCE(unhandled_read_once_, r, "XMA: Read from unknown register ({:04X})", r);
      }
      break;
  }

  return std::byteswap(register_file_[r]);
}

void XMADecoder::WriteRegister(u32 addr, u32 value) {
  REX_PROFILE_SCOPE("apu");

  u32 r = (addr & 0xFFFF) / 4;
  value = std::byteswap(value);

  REX_ASSERT(r < XMARegisterFile::kRegisterCount);
  register_file_[r] = value;

  if (r >= XMARegister::Context0Kick && r <= XMARegister::Context9Kick) {
    // XMAEnableContext writes the kick registers.
    const u32 kick_index = r - XMARegister::Context0Kick;
    const u32 base_context_id = kick_index * 32;
    const u32 kicked_value = value;
    for (u32 bits = kicked_value; bits != 0; bits &= bits - 1) {
      const u32 i = static_cast<u32>(std::countr_zero(bits));
      contexts_[base_context_id + i].Enable();
    }
    if (GetXmaSettings().async_decode.Get() &&
        worker_loop_running_.load(std::memory_order_acquire)) {
      // The XMA Decoder pool decodes it; lock, clear and a blocking wait decode a kick a worker
      // has not reached yet, so each kick still gets exactly one pass before the guest touches it.
      MarkPending(kick_index, kicked_value);
      return;
    }
    // Inline: waiting on the worker instead stalled the audio thread 50 to 100ms in kick bursts.
    for (u32 bits = kicked_value; bits != 0; bits &= bits - 1) {
      const u32 i = static_cast<u32>(std::countr_zero(bits));
      WorkContext(contexts_[base_context_id + i]);
    }
  } else if (r >= XMARegister::Context0Lock && r <= XMARegister::Context9Lock) {
    // XMADisableContext writes the lock registers.
    const u32 base_context_id = (r - XMARegister::Context0Lock) * 32;
    for (u32 bits = value; bits != 0; bits &= bits - 1) {
      const u32 i = static_cast<u32>(std::countr_zero(bits));
      auto& context = contexts_[base_context_id + i];
      WorkContext(context);
      context.Disable();
      // Block until an in flight decode finishes before the guest may modify the context.
      context.WaitIdle(false);
    }
  } else if (r >= XMARegister::Context0Clear && r <= XMARegister::Context9Clear) {
    const u32 base_context_id = (r - XMARegister::Context0Clear) * 32;
    for (u32 bits = value; bits != 0; bits &= bits - 1) {
      const u32 i = static_cast<u32>(std::countr_zero(bits));
      XMAContext& context = contexts_[base_context_id + i];
      WorkContext(context);
      context.Clear();
    }
  } else {
    // Register 0x0601 receives 0x02000000 and 0x03000000 around a lock operation.
    const auto register_info = register_file_.GetRegisterInfo(r);
    if (register_info) {
      REXAPU_WARN_ONCE(unhandled_write_once_, r,
                       "XMA: Write to unhandled register ({:04X}, {}) value {:08X}", r,
                       register_info->name, value);
    } else {
      REXAPU_WARN_ONCE(unhandled_write_once_, r,
                       "XMA: Write to unknown register ({:04X}) value {:08X}", r, value);
    }
  }
}

void XMADecoder::Pause() {
  std::unique_lock<std::mutex> lock(wake_mutex_);
  if (paused_.load(std::memory_order_relaxed)) {
    return;
  }
  paused_.store(true, std::memory_order_release);
  // No worker loop to park (not started yet, or already shut down): waiting would never return.
  if (active_workers_ == 0) {
    return;
  }
  wake_cv_.notify_all();
  pause_cv_.wait(lock, [&] { return paused_workers_ >= active_workers_ || active_workers_ == 0; });
}

void XMADecoder::Resume() {
  std::unique_lock<std::mutex> lock(wake_mutex_);
  if (!paused_.load(std::memory_order_relaxed)) {
    return;
  }
  paused_.store(false, std::memory_order_release);
  wake_cv_.notify_all();
}

bool XMADecoder::CaptureSavepoint(SavepointState& state) {
  if (!paused_) return false;
  std::copy(std::begin(register_file_.values), std::end(register_file_.values), state.registers.begin());
  state.context_bitmap = context_bitmap_.GetWords();
  state.contexts.resize(kContextCount);
  for (u32 i = 0; i < kContextCount; ++i) contexts_[i].CaptureSavepoint(state.contexts[i]);
  return true;
}

bool XMADecoder::RestoreSavepoint(const SavepointState& state) {
  if (!paused_ || state.contexts.size() != kContextCount ||
      state.context_bitmap.size() != context_bitmap_.GetWords().size() ||
      state.registers[XMARegister::kContextArrayAddress] !=
          register_file_[XMARegister::kContextArrayAddress]) {
    return false;
  }
  std::copy(state.registers.begin(), state.registers.end(), std::begin(register_file_.values));
  context_bitmap_.GetWords() = state.context_bitmap;
  for (auto& word : pending_) word.store(0);
  for (u32 i = 0; i < kContextCount; ++i) {
    contexts_[i].RestoreSavepoint(state.contexts[i]);
    // A context saved enabled was kicked and not yet decoded: the worker owes it a pass.
    if (contexts_[i].IsEnabled()) pending_[i / 64].fetch_or(u64{1} << (i % 64));
  }
  return true;
}

}  // namespace rex::kernel
