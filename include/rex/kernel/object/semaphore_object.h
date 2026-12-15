/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @file        kernel/object/semaphore_object.h
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @remarks     Parts derived from Xenia (Ben Vanik, 2022).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2015).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2020).
 */

#pragma once

#include <memory>

#include <rex/assert.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/types/list.h>
#include <rex/kernel/types/memory.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/types/thread.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>
#include <rex/platform/timer.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::kernel {

struct SemaphoreObject {
  /**
   * Constructs a semaphore from a starting count and a maximum count.
   *
   * @param maximum_count_in The count the semaphore cannot exceed.
   */
  REX_KERNEL_API SemaphoreObject(i32 initial_count, i32 maximum_count_in);

  /**
   * Constructs a semaphore from a guest semaphore.
   *
   * @param header The guest semaphore whose signal state and limit initialize the object.
   */
  REX_KERNEL_API explicit SemaphoreObject(const X_KSEMAPHORE& header);

  /** Host semaphore that carries the count and wakes waiters. */
  PublishedPtr<rex::platform::Semaphore> semaphore;
  /** Set when released from the audio worker; a thread waiting on it is an audio feeder. */
  std::atomic<bool> signalled_from_audio{false};
  u32 maximum_count = 0;

  /**
   * Releases a semaphore.
   *
   * @param out_previous_count Receives the count before the release, may be null.
   * @return True when the release stayed within the maximum count.
   */
  REX_KERNEL_API bool Release(i32 release_count, i32* out_previous_count);

  static constexpr u32 kMaybePositive = 1u << 0;
  static constexpr u32 kSyncEpochStep = 1u << 1;

  /** Packed fast-path state: bit 0 = maybe count > 0, bits 1..31 = release epoch. */
  std::atomic<u32> sync_state{0};

  void NoteExternalRelease() noexcept {
    u32 cur = sync_state.load(std::memory_order_relaxed);
    u32 next = 0;
    do {
      next = ((cur + kSyncEpochStep) & ~kMaybePositive) | kMaybePositive;
    } while (!sync_state.compare_exchange_weak(cur, next, std::memory_order_seq_cst,
                                               std::memory_order_relaxed));
  }

  void NoteWaitTimedOut(u32 observed_before) noexcept {
    if ((observed_before & kMaybePositive) == 0) {
      return;
    }
    u32 expected = observed_before;
    sync_state.compare_exchange_strong(expected, observed_before & ~kMaybePositive,
                                       std::memory_order_seq_cst, std::memory_order_relaxed);
  }

  void SetHostPositiveKnown(bool positive) noexcept {
    u32 cur = sync_state.load(std::memory_order_relaxed);
    u32 next = 0;
    do {
      const u32 base = (cur + kSyncEpochStep) & ~kMaybePositive;
      next = positive ? (base | kMaybePositive) : base;
    } while (!sync_state.compare_exchange_weak(cur, next, std::memory_order_seq_cst,
                                               std::memory_order_relaxed));
  }
};

}  // namespace rex::kernel
