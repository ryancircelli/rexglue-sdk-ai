// SPDX-License-Identifier: 0BSD
/**
 * @file        swap_fence_pacer.h
 * @brief       Coordinates guest VdSwap calls with GPU VSync WAIT_REG_MEM and post-swap fences.
 *
 * When a guest renders faster than the display refresh rate with VSync enabled, XDK D3D9 queues a
 * VSync WAIT_REG_MEM followed by a frame fence write after VdSwap, then renders the next frame and
 * busy-spins in guest code (BlockOnFence) waiting for the previous frame's fence. Pacing VdSwap on
 * the previous frame's post-VSync fence completion eliminates the pure-guest spin while preserving
 * full CPU/GPU frame pipelining and zero-overhead bypass when VSync is off or GPU-bound.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include <rex/platform.h>

namespace rex {

class REX_BASE_API SwapFencePacer {
 public:
  static constexpr uint32_t kDefaultVsyncStreak = 4;
  static constexpr std::chrono::milliseconds kDefaultMaxWait{50};

  SwapFencePacer() = default;
  ~SwapFencePacer() = default;

  SwapFencePacer(const SwapFencePacer&) = delete;
  SwapFencePacer& operator=(const SwapFencePacer&) = delete;

  static SwapFencePacer& Instance();

  // Enable/disable pacing (defaults to enabled unless REX_SWAP_FENCE_PACE=0).
  void SetEnabled(bool enabled);
  bool IsEnabled() const;

  // Command processor lifecycle (called on GPU command thread / shutdown).
  void OnCommandProcessorStart();
  void OnCommandProcessorShutdown();

  // Called by VdSwap_entry on the guest thread before writing PM4_XE_SWAP.
  // Returns true if the caller slept waiting for the prior swap's post-VSync fence.
  bool WaitBeforeSwap(std::chrono::milliseconds max_wait = kDefaultMaxWait);

  // Called by VdSwap_entry on the guest thread after writing PM4_XE_SWAP.
  void NoteSwapIssued();

  // Called when the guest kicks CP_RB_WPTR so the GPU sees the issued swap.
  void OnWritePointerUpdated();

  // Called by CommandProcessor when executing PM4_XE_SWAP.
  void OnSwapExecuted();

  // Called by CommandProcessor inside WAIT_REG_MEM when VSync is active and
  // the condition is not yet met. Wakes immediately on OnVblank() or after timeout.
  void WaitForVblankTick(std::chrono::milliseconds timeout);

  // Called by CommandProcessor when a WAIT_REG_MEM that slept finishes.
  void OnWaitRegMemVsyncExit();

  // Called by the VSync thread right after delivering a VBlank interrupt.
  void OnVblank();

  // Called by CommandProcessor right after writing a guest fence word
  // (SCRATCH_REG0..7 writeback or EVENT_WRITE_SHD).
  void OnGuestFenceWrite();

  // Called by CommandProcessor after finishing a primary ring buffer batch
  // and publishing read_ptr_writeback.
  void OnPrimaryBatchFinished();

  // Diagnostic counters for testing and telemetry.
  uint64_t wait_count() const { return wait_count_.load(std::memory_order_relaxed); }
  uint64_t issued_swaps() const { return issued_swaps_.load(std::memory_order_acquire); }
  uint64_t completed_swaps() const { return completed_swaps_.load(std::memory_order_acquire); }
  bool active() const { return active_.load(std::memory_order_acquire); }

 private:
  mutable std::mutex mutex_;
  std::condition_variable swap_cv_;
  std::condition_variable vblank_cv_;

  std::atomic<bool> enabled_{true};
  std::atomic<bool> active_{false};
  std::atomic<bool> in_vsync_wait_{false};
  std::atomic<bool> pending_fence_after_vsync_wait_{false};
  std::atomic<uint32_t> vsync_wait_streak_{0};
  std::atomic<uint32_t> vblank_waiters_{0};
  std::atomic<uint64_t> issued_swaps_{0};
  std::atomic<uint64_t> kicked_swaps_{0};
  std::atomic<uint64_t> gpu_swap_count_{0};
  std::atomic<uint64_t> completed_swaps_{0};
  std::atomic<uint64_t> vblank_seq_{0};
  std::atomic<uint64_t> wait_count_{0};

  bool slept_in_vsync_wait_ = false;
};

}  // namespace rex
