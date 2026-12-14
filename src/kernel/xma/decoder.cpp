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

#include <bit>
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
              "Kicked XMA contexts decode on the XMA Decoder thread instead of the guest thread that "
              "kicked them; off decodes inline on the kicking thread, for A/B runs on one build");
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

  work_event_ = rex::platform::Event::CreateAutoResetEvent(false);
  REX_ASSERT(work_event_ != nullptr);
  worker_exited_ = rex::platform::Event::CreateManualResetEvent(false);
  // Set before the spawn: a kick right after Setup queues for the worker, which scans on start.
  worker_loop_running_ = true;
  worker_ = rex::platform::Spawn("XMA Decoder", [this](const std::stop_token& stop) {
    WorkerThreadMain(stop);
    worker_exited_->Set();
  });

  return X_STATUS_SUCCESS;
}

void XMADecoder::WorkerThreadMain(const std::stop_token& stop) {
  REXAPU_INFO("XMA Decoder: {}", rex::thread::SetThreadAudioPriority(
                                     GetRuntimeSettings().audio_thread_policy.Get()));
  REXAPU_INFO("XMA Decoder: xma.async_decode = {}", GetXmaSettings().async_decode.Get());
  while (!stop.stop_requested()) {
    for (u32 w = 0; w < pending_.size() && !stop.stop_requested(); ++w) {
      for (u64 bits = pending_[w].exchange(0, std::memory_order_acq_rel); bits; bits &= bits - 1) {
        WorkContext(contexts_[w * 64 + std::countr_zero(bits)]);
      }
    }

    if (paused_) {
      pause_fence_.Signal();
      resume_fence_.Wait();
      // Kicks during the pause and a restore's enabled contexts set bits without a wake.
      continue;
    }

    // Pairs with MarkPending (seq_cst both sides): either this re-check sees the new bit or the
    // kicker sees worker_idle_ and sets work_event_, so no kick is left asleep.
    worker_idle_.store(true);
    if (HasPending()) {
      worker_idle_.store(false);
      continue;
    }
    rex::platform::Wait(work_event_.get(), false);
    worker_idle_.store(false);
  }
  worker_loop_running_ = false;
}

void XMADecoder::WorkContext(XMAContext& context) {
  if (context.Work()) {
    context.SignalWorkDone();
    REX_PERF_INC("xma_frames_decoded");
  }
}

void XMADecoder::MarkPending(u32 kick_index, u32 bits) {
  pending_[kick_index / 2].fetch_or(u64{bits} << (32 * (kick_index & 1)));
  if (worker_idle_.exchange(false)) {
    work_event_->Set();
  }
}

bool XMADecoder::HasPending() const {
  for (const auto& word : pending_) {
    if (word.load()) {
      return true;
    }
  }
  return false;
}

void XMADecoder::Shutdown() {
  rex::ppc::DetachMMIO(rex::ppc::MMIOBlock::kAPU, this);
  if (!worker_.joinable()) {
    return;
  }

  worker_.request_stop();
  work_event_->Set();
  if (paused_) {
    Resume();
  }

  if (rex::platform::Wait(worker_exited_.get(), false, std::chrono::milliseconds(2000)) ==
      rex::platform::WaitResult::kTimeout) {
    REXAPU_WARN("XMA: Worker thread did not exit within 2s, waiting for it");
  }
  worker_.join();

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
    u32 base_context_id = kick_index * 32;
    u32 kicked_value = value;
    for (int i = 0; value && i < 32; ++i, value >>= 1) {
      if (value & 1) {
        u32 context_id = base_context_id + i;
        auto& context = contexts_[context_id];
        context.Enable();
      }
    }
    if (GetXmaSettings().async_decode.Get() && worker_loop_running_) {
      // The XMA Decoder thread decodes it; lock, clear and a blocking wait decode a kick it has
      // not reached yet, so each kick still gets exactly one pass before the guest touches it.
      MarkPending(kick_index, kicked_value);
      return;
    }
    // Inline: waiting on the worker instead stalled the audio thread 50 to 100ms in kick bursts.
    for (int i = 0; kicked_value && i < 32; ++i, kicked_value >>= 1) {
      if (kicked_value & 1) {
        WorkContext(contexts_[base_context_id + i]);
      }
    }
    work_event_->Set();
  } else if (r >= XMARegister::Context0Lock && r <= XMARegister::Context9Lock) {
    // XMADisableContext writes the lock registers.
    u32 base_context_id = (r - XMARegister::Context0Lock) * 32;
    for (int i = 0; value && i < 32; ++i, value >>= 1) {
      if (value & 1) {
        u32 context_id = base_context_id + i;
        auto& context = contexts_[context_id];
        WorkContext(context);
        context.Disable();
        // Block until an in flight decode finishes before the guest may modify the context.
        context.WaitIdle(false);
      }
    }
  } else if (r >= XMARegister::Context0Clear && r <= XMARegister::Context9Clear) {
    u32 base_context_id = (r - XMARegister::Context0Clear) * 32;
    for (int i = 0; value && i < 32; ++i, value >>= 1) {
      if (value & 1) {
        u32 context_id = base_context_id + i;
        XMAContext& context = contexts_[context_id];
        WorkContext(context);
        context.Clear();
      }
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
  if (paused_) {
    return;
  }
  paused_ = true;
  // No worker loop to park (not started yet, or already shut down): waiting would never return.
  if (!worker_loop_running_) {
    return;
  }

  if (work_event_) {
    work_event_->Set();
  }
  pause_fence_.Wait();
}

void XMADecoder::Resume() {
  if (!paused_) {
    return;
  }
  paused_ = false;

  resume_fence_.Signal();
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
