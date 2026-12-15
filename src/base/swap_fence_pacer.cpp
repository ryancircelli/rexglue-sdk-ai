// SPDX-License-Identifier: 0BSD
/**
 * @file        base/swap_fence_pacer.cpp
 * @brief       Coordinates guest VdSwap calls with GPU VSync WAIT_REG_MEM and post-swap fences.
 */

#include <rex/swap_fence_pacer.h>
#include <rex/ui/ios_host_surface_c.h>

#include <cstdlib>

namespace rex {

SwapFencePacer& SwapFencePacer::Instance() {
  static SwapFencePacer inst;
  static std::once_flag init_once;
  std::call_once(init_once, [] {
    const char* env = std::getenv("REX_SWAP_FENCE_PACE");
    if (env && env[0] == '0') {
      inst.SetEnabled(false);
    }
  });
  return inst;
}

void SwapFencePacer::SetEnabled(bool enabled) {
  enabled_.store(enabled, std::memory_order_release);
  if (!enabled) {
    std::lock_guard lock(mutex_);
    swap_cv_.notify_all();
  }
}

bool SwapFencePacer::IsEnabled() const {
  return enabled_.load(std::memory_order_acquire);
}

void SwapFencePacer::OnCommandProcessorStart() {
  std::lock_guard lock(mutex_);
  issued_swaps_.store(0, std::memory_order_release);
  kicked_swaps_.store(0, std::memory_order_release);
  gpu_swap_count_.store(0, std::memory_order_release);
  completed_swaps_.store(0, std::memory_order_release);
  in_vsync_wait_.store(false, std::memory_order_release);
  pending_fence_after_vsync_wait_.store(false, std::memory_order_release);
  vsync_wait_streak_.store(0, std::memory_order_release);
  slept_in_vsync_wait_ = false;
  active_.store(true, std::memory_order_release);
}

void SwapFencePacer::OnCommandProcessorShutdown() {
  {
    std::lock_guard lock(mutex_);
    active_.store(false, std::memory_order_release);
    in_vsync_wait_.store(false, std::memory_order_release);
    pending_fence_after_vsync_wait_.store(false, std::memory_order_release);
    vsync_wait_streak_.store(0, std::memory_order_release);
    slept_in_vsync_wait_ = false;
  }
  swap_cv_.notify_all();
  vblank_cv_.notify_all();
}

bool SwapFencePacer::WaitBeforeSwap(std::chrono::milliseconds max_wait) {
  if (!enabled_.load(std::memory_order_acquire) ||
      !active_.load(std::memory_order_acquire) ||
      rex_ios_is_shutdown_requested() != 0) {
    return false;
  }
  const uint64_t target = issued_swaps_.load(std::memory_order_acquire);
  if (target == 0 || completed_swaps_.load(std::memory_order_acquire) >= target) {
    return false;
  }
  if (kicked_swaps_.load(std::memory_order_acquire) < target) {
    return false;
  }
  if (!in_vsync_wait_.load(std::memory_order_acquire) &&
      vsync_wait_streak_.load(std::memory_order_acquire) == 0) {
    return false;
  }

  std::unique_lock lock(mutex_);
  if (!enabled_.load(std::memory_order_acquire) ||
      !active_.load(std::memory_order_acquire) ||
      rex_ios_is_shutdown_requested() != 0) {
    return false;
  }
  const uint64_t locked_target = issued_swaps_.load(std::memory_order_acquire);
  if (locked_target == 0 ||
      completed_swaps_.load(std::memory_order_acquire) >= locked_target ||
      kicked_swaps_.load(std::memory_order_acquire) < locked_target) {
    return false;
  }
  if (!in_vsync_wait_.load(std::memory_order_acquire) &&
      vsync_wait_streak_.load(std::memory_order_acquire) == 0) {
    return false;
  }

  wait_count_.fetch_add(1, std::memory_order_relaxed);
  swap_cv_.wait_for(lock, max_wait, [&] {
    if (completed_swaps_.load(std::memory_order_acquire) >= locked_target) {
      return true;
    }
    return rex_ios_is_shutdown_requested() != 0 ||
           !enabled_.load(std::memory_order_acquire) ||
           !active_.load(std::memory_order_acquire);
  });
  return true;
}

void SwapFencePacer::NoteSwapIssued() {
  issued_swaps_.fetch_add(1, std::memory_order_acq_rel);
}

void SwapFencePacer::OnWritePointerUpdated() {
  const uint64_t issued = issued_swaps_.load(std::memory_order_acquire);
  if (kicked_swaps_.load(std::memory_order_acquire) == issued) {
    return;
  }
  std::lock_guard lock(mutex_);
  kicked_swaps_.store(issued_swaps_.load(std::memory_order_acquire),
                      std::memory_order_release);
}

void SwapFencePacer::OnSwapExecuted() {
  std::lock_guard lock(mutex_);
  gpu_swap_count_.fetch_add(1, std::memory_order_acq_rel);
  slept_in_vsync_wait_ = false;
  pending_fence_after_vsync_wait_.store(false, std::memory_order_release);
}

void SwapFencePacer::WaitForVblankTick(std::chrono::milliseconds timeout) {
  const bool swap_in_flight =
      issued_swaps_.load(std::memory_order_acquire) >
          completed_swaps_.load(std::memory_order_acquire) ||
      gpu_swap_count_.load(std::memory_order_acquire) >
          completed_swaps_.load(std::memory_order_acquire);

  vblank_waiters_.fetch_add(1, std::memory_order_acq_rel);
  {
    std::unique_lock lock(mutex_);
    if (swap_in_flight) {
      in_vsync_wait_.store(true, std::memory_order_release);
      slept_in_vsync_wait_ = true;
      vsync_wait_streak_.store(kDefaultVsyncStreak, std::memory_order_release);
    }
    const uint64_t seen_vblank = vblank_seq_.load(std::memory_order_acquire);
    vblank_cv_.wait_for(lock, timeout, [&] {
      return vblank_seq_.load(std::memory_order_acquire) != seen_vblank ||
             !active_.load(std::memory_order_acquire);
    });
  }
  vblank_waiters_.fetch_sub(1, std::memory_order_acq_rel);
}

void SwapFencePacer::OnWaitRegMemVsyncExit() {
  std::lock_guard lock(mutex_);
  in_vsync_wait_.store(false, std::memory_order_release);
  if (slept_in_vsync_wait_) {
    pending_fence_after_vsync_wait_.store(true, std::memory_order_release);
  }
}

void SwapFencePacer::OnVblank() {
  vblank_seq_.fetch_add(1, std::memory_order_acq_rel);
  if (vblank_waiters_.load(std::memory_order_acquire) > 0) {
    std::lock_guard lock(mutex_);
    vblank_cv_.notify_all();
  }
}

void SwapFencePacer::OnGuestFenceWrite() {
  if (!pending_fence_after_vsync_wait_.load(std::memory_order_acquire)) {
    return;
  }
  bool notify = false;
  {
    std::lock_guard lock(mutex_);
    if (pending_fence_after_vsync_wait_.load(std::memory_order_acquire)) {
      const uint64_t gpu_swaps = gpu_swap_count_.load(std::memory_order_acquire);
      if (gpu_swaps > completed_swaps_.load(std::memory_order_acquire)) {
        completed_swaps_.store(gpu_swaps, std::memory_order_release);
        pending_fence_after_vsync_wait_.store(false, std::memory_order_release);
        notify = true;
      }
    }
  }
  if (notify) {
    swap_cv_.notify_all();
  }
}

void SwapFencePacer::OnPrimaryBatchFinished() {
  if (gpu_swap_count_.load(std::memory_order_acquire) <=
      completed_swaps_.load(std::memory_order_acquire)) {
    return;
  }
  bool notify = false;
  {
    std::lock_guard lock(mutex_);
    const uint64_t gpu_swaps = gpu_swap_count_.load(std::memory_order_acquire);
    if (gpu_swaps > completed_swaps_.load(std::memory_order_acquire)) {
      completed_swaps_.store(gpu_swaps, std::memory_order_release);
      pending_fence_after_vsync_wait_.store(false, std::memory_order_release);
      if (!slept_in_vsync_wait_) {
        const uint32_t streak = vsync_wait_streak_.load(std::memory_order_acquire);
        if (streak > 0) {
          vsync_wait_streak_.store(streak - 1, std::memory_order_release);
        }
      }
      slept_in_vsync_wait_ = false;
      notify = true;
    }
  }
  if (notify) {
    swap_cv_.notify_all();
  }
}

}  // namespace rex
