/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <array>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

#include "kernel/xma/context.h"
#include "kernel/xma/register_file.h"
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/types.h>
#include <rex/bit.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/heap.h>
#include <rex/platform/sync.h>

namespace rex::kernel {

class FunctionDispatcher;

struct XMA_CONTEXT_DATA;

/**
 * Decodes XMA audio for the APU.
 * Titles reach it through the XMA exports or by writing the contexts and registers,
 * after mapping them with MmMapIoSpace.
 */
class XMADecoder {
 public:
  static constexpr u32 kContextCount = 320;
  struct SavepointState {
    std::array<u32, XMARegisterFile::kRegisterCount> registers;
    std::vector<u64> context_bitmap;
    std::vector<XMAContext::SavepointState> contexts;
  };
  explicit XMADecoder(FunctionDispatcher* function_dispatcher);
  ~XMADecoder();

  GuestAddressSpace* GetAddressSpace() const { return memory_; }
  FunctionDispatcher* GetFunctionDispatcher() const { return function_dispatcher_; }

  /**
   * Contexts reside in physical memory and the ContextArrayAddress register holds the physical
   * address of the array.
   */
  X_STATUS Setup();
  void Shutdown();

  u32 GetContextArrayAddress() const { return register_file_[XMARegister::kContextArrayAddress]; }

  u32 AllocateContext();

  /** Releases a context. Does nothing for a pointer that is not an allocated context. */
  void ReleaseContext(u32 context_ptr);

  /**
   * Waits for a context to finish its current packet, or checks without waiting when poll is set.
   *
   * @param poll True to check without waiting.
   * @return True when the context is idle or the pointer is not a context.
   */
  bool BlockOnContext(u32 context_ptr, bool poll);

  /**
   * Sets the bit of a context in an indexed register such as the Kick or Lock registers.
   *
   * @param base_register The first register of the indexed set.
   * @return False, with no register written, when the address is not inside the context array.
   */
  bool SignalContext(u32 base_register, u32 context_physical_address);

  /**
   * Register 0x0606 returns a rotating context index so a title never sees a stuck context.
   *
   * @param addr Register address. Its low 16 bits select the register.
   * @return The register value, byte swapped.
   */
  u32 ReadRegister(u32 addr);
  void WriteRegister(u32 addr, u32 value);

  bool IsPaused() const { return paused_; }
  void Pause();
  void Resume();
  bool CaptureSavepoint(SavepointState& state);
  bool RestoreSavepoint(const SavepointState& state);

 protected:
  int GetContextID(u32 context_ptr) const;

 private:
  void WorkerThreadMain(const std::stop_token& stop);
  /** Runs one decode pass of a kicked context; a context that is not enabled is left alone. */
  static void WorkContext(XMAContext& context);
  /** Queues kicked contexts (bits of one 32-context kick register) for the worker. */
  void MarkPending(u32 kick_index, u32 bits);
  bool HasPending() const;

  static u32 MMIOReadRegisterThunk(void* context, u32 addr) {
    return static_cast<XMADecoder*>(context)->ReadRegister(addr);
  }
  static void MMIOWriteRegisterThunk(void* context, u32 addr, u32 value) {
    static_cast<XMADecoder*>(context)->WriteRegister(addr, value);
  }

 protected:
  GuestAddressSpace* memory_ = nullptr;
  FunctionDispatcher* function_dispatcher_ = nullptr;

  std::unique_ptr<rex::platform::Event> work_event_ = nullptr;
  std::unique_ptr<rex::platform::Event> worker_exited_ = nullptr;
  std::jthread worker_;

  std::atomic<bool> paused_ = false;
  /** WorkerThreadMain is inside its loop: only then can it park for Pause(). */
  std::atomic<bool> worker_loop_running_ = false;
  rex::platform::Fence pause_fence_;  /**< Signaled when the worker paused */
  rex::platform::Fence resume_fence_; /**< Signaled when resume is requested */
  /** Kicked contexts the worker has not visited yet, one bit per context. */
  std::array<std::atomic<u64>, kContextCount / 64> pending_{};
  /** The worker found no pending bit and is about to wait (or waits) on work_event_. */
  std::atomic<bool> worker_idle_ = false;

  XMARegisterFile register_file_;
  rex::log::OncePerKey<XMARegisterFile::kRegisterCount> unhandled_read_once_;
  rex::log::OncePerKey<XMARegisterFile::kRegisterCount> unhandled_write_once_;

  XMAContext contexts_[kContextCount];
  BitMap context_bitmap_;

  u32 context_data_first_ptr_ = 0;
  u32 context_data_last_ptr_ = 0;
};

}  // namespace rex::kernel
