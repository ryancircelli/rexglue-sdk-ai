/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @file        kernel/object/event_object.h
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @remarks     Parts derived from Xenia (Ben Vanik, 2022).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2015).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2020).
 */

#pragma once

#include <atomic>
#include <memory>
#include <thread>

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

struct X_KEVENT {
  X_DISPATCH_HEADER header;
};
REX_STATIC_ASSERT_SIZE(X_KEVENT, 0x10);

class IGuestEvent {
 public:
  virtual ~IGuestEvent() = default;

  /**
   * @return The previous state as the kernel reports it, always 1.
   */
  virtual i32 Set() = 0;

  /**
   * @return The previous state as the kernel reports it, always 1.
   */
  virtual i32 Reset() = 0;
};

struct EventObject : IGuestEvent {
  /**
   * @param manual_reset_in True for a notification event, false for a synchronization event.
   * @param initial_state True when the event starts signaled.
   */
  REX_KERNEL_API EventObject(bool manual_reset_in, bool initial_state);

  /**
   * @param header The dispatch header of a title event, whose type and signal state initialize the
   * object.
   */
  REX_KERNEL_API explicit EventObject(const X_DISPATCH_HEADER& header);

  /** True for a notification event, false for a synchronization event that resets on a wait. */
  std::atomic<bool> manual_reset{false};
  /** Set when signalled from the audio worker; a thread waiting on it is an audio feeder. */
  std::atomic<bool> signalled_from_audio{false};
  /** Host event that carries the signal state and wakes waiters. */
  PublishedPtr<rex::platform::Event> event;
  /**
   * Dispatch header in guest memory for an event the title initialised itself, else null. Set and
   * Reset store its signal state, so a title that rewrites the header in place can clear a signal.
   */
  X_DISPATCH_HEADER* guest_header = nullptr;

  /**
   * Reads the type and the live state of an event.
   *
   * @param out_type Receives 0 for a manual reset event and 1 otherwise, may be null.
   * @param out_state Receives 1 when signaled and 0 otherwise, may be null.
   */
  REX_KERNEL_API void Query(u32* out_type, u32* out_state);

  REX_KERNEL_API i32 Set() override;

  /**
   * Signals an event and releases the current waiters.
   *
   * @return The previous state as the kernel reports it, always 1.
   */
  REX_KERNEL_API i32 Pulse();

  REX_KERNEL_API i32 Reset() override;

  /**
   * Drops a host signal the title cleared by writing zero to the signal state of its header, as a
   * title does when it initialises an event in place without KeInitializeEvent.
   */
  REX_KERNEL_API void FollowGuestHeader();

  static constexpr u64 kMaybeSignaled = 1ull << 0;
  static constexpr u64 kDefSignaled = 1ull << 1;
  static constexpr u64 kClaiming = 1ull << 2;
  static constexpr u64 kWaiterOne = 1ull << 3;
  static constexpr u64 kWaiterMask = 0xFFFFull << 3;
  static constexpr u64 kSyncEpochStep = 1ull << 19;
  static constexpr u64 kEpochMask = ~(kMaybeSignaled | kDefSignaled | kClaiming | kWaiterMask);

  /**
   * Single-word atomic fast-path state (bit 0 = maybe signaled, bit 1 = definitely signaled,
   * bit 2 = exclusive auto-reset claim resetting host event, bits 3..18 = active waiter count,
   * bits 19..63 = mutation epoch). Packing waiters, claim bit and signal bits into one 64-bit
   * word eliminates TOCTOU/ABA races between Set/Reset/Pulse and Wait.
   */
  std::atomic<u64> sync_state{0};

  static void SpinForClaim(const std::atomic<u64>& state, u64& cur) noexcept {
    while ((cur & kClaiming) != 0) [[unlikely]] {
      std::this_thread::yield();
      cur = state.load(std::memory_order_acquire);
    }
  }

  u64 BeginSignalTransitionFrom(u64 cur) noexcept {
    u64 next = 0;
    do {
      if ((cur & kClaiming) != 0) [[unlikely]] {
        SpinForClaim(sync_state, cur);
      }
      const u64 waiters = cur & kWaiterMask;
      const u64 epoch = (cur & kEpochMask) + kSyncEpochStep;
      next = epoch | waiters | kMaybeSignaled;
    } while (!sync_state.compare_exchange_weak(cur, next, std::memory_order_seq_cst,
                                               std::memory_order_relaxed));
    return next;
  }

  u64 BeginSignalTransition() noexcept {
    return BeginSignalTransitionFrom(sync_state.load(std::memory_order_relaxed));
  }

  void FinishSignalTransition(u64 started, bool is_manual_reset) noexcept {
    if (is_manual_reset) {
      // Manual-reset waiters do not consume the signal, so kDefSignaled stays valid across
      // concurrent waiter count changes as long as no state mutation advanced the epoch.
      const u64 started_epoch = started & kEpochMask;
      u64 cur = started;
      while ((cur & kEpochMask) == started_epoch) {
        if (sync_state.compare_exchange_weak(cur, cur | kDefSignaled, std::memory_order_seq_cst,
                                             std::memory_order_relaxed)) {
          break;
        }
      }
      return;
    }
    if ((started & kWaiterMask) == 0) {
      u64 expected = started;
      sync_state.compare_exchange_strong(expected, started | kDefSignaled,
                                         std::memory_order_seq_cst, std::memory_order_relaxed);
    }
  }

  void FinishSignalTransition(u64 started) noexcept {
    FinishSignalTransition(started, manual_reset.load(std::memory_order_relaxed));
  }

  u64 BeginClearTransitionFrom(u64 cur) noexcept {
    u64 next = 0;
    do {
      if ((cur & kClaiming) != 0) [[unlikely]] {
        SpinForClaim(sync_state, cur);
      }
      const u64 waiters = cur & kWaiterMask;
      const u64 maybe = cur & kMaybeSignaled;
      const u64 epoch = (cur & kEpochMask) + kSyncEpochStep;
      next = epoch | waiters | maybe;
    } while (!sync_state.compare_exchange_weak(cur, next, std::memory_order_seq_cst,
                                               std::memory_order_relaxed));
    return next;
  }

  u64 BeginClearTransition() noexcept {
    return BeginClearTransitionFrom(sync_state.load(std::memory_order_relaxed));
  }

  void FinishClearTransition(u64 started) noexcept {
    const u64 started_epoch = started & kEpochMask;
    u64 cur = started;
    while ((cur & kEpochMask) == started_epoch) {
      if (sync_state.compare_exchange_weak(cur, cur & ~kMaybeSignaled, std::memory_order_seq_cst,
                                           std::memory_order_relaxed)) {
        break;
      }
    }
  }

  /**
   * Exclusively claims a definitely-signaled, zero-waiter auto-reset event so the caller can
   * reset the host event directly instead of allocating a full host wait registration.
   * The caller must load event.get() BEFORE calling this and call FinishClaimAutoReset() right
   * after host->Reset().
   */
  bool TryClaimAutoReset(u64 cur, u64& out_claimed) noexcept {
    if ((cur & (kDefSignaled | kWaiterMask | kClaiming)) != kDefSignaled) {
      return false;
    }
    const u64 next = ((cur & kEpochMask) + kSyncEpochStep) | kMaybeSignaled | kClaiming;
    if (!sync_state.compare_exchange_strong(cur, next, std::memory_order_seq_cst,
                                            std::memory_order_relaxed)) {
      return false;
    }
    out_claimed = next;
    return true;
  }

  void FinishClaimAutoReset(u64 claimed) noexcept {
    sync_state.store(claimed & ~(kClaiming | kMaybeSignaled | kDefSignaled),
                     std::memory_order_seq_cst);
  }

  u64 EnterWait(bool is_manual_reset) noexcept {
    u64 cur = sync_state.load(std::memory_order_relaxed);
    u64 next = 0;
    do {
      if ((cur & kClaiming) != 0) [[unlikely]] {
        SpinForClaim(sync_state, cur);
      }
      if (is_manual_reset) {
        next = cur + kWaiterOne;
      } else {
        const u64 waiters = ((cur & kWaiterMask) + kWaiterOne) & kWaiterMask;
        const u64 maybe = cur & kMaybeSignaled;
        const u64 epoch = (cur & kEpochMask) + kSyncEpochStep;
        next = epoch | waiters | maybe;
      }
    } while (!sync_state.compare_exchange_weak(cur, next, std::memory_order_seq_cst,
                                               std::memory_order_relaxed));
    return next;
  }

  void LeaveWait() noexcept { sync_state.fetch_sub(kWaiterOne, std::memory_order_seq_cst); }

  void NoteWaitUnsignaled(u64 observed_before) noexcept {
    if ((observed_before & (kMaybeSignaled | kDefSignaled)) == 0) {
      return;
    }
    const u64 observed_epoch = observed_before & kEpochMask;
    u64 cur = observed_before;
    while ((cur & kEpochMask) == observed_epoch) {
      if ((cur & (kMaybeSignaled | kDefSignaled)) == 0) {
        break;
      }
      if (sync_state.compare_exchange_weak(cur, cur & ~(kMaybeSignaled | kDefSignaled),
                                           std::memory_order_seq_cst, std::memory_order_relaxed)) {
        break;
      }
    }
  }

  void NoteExternalSignal() noexcept { (void)BeginSignalTransition(); }

  void SetHostStateKnown(bool signaled) noexcept {
    u64 cur = sync_state.load(std::memory_order_relaxed);
    u64 next = 0;
    do {
      if ((cur & kClaiming) != 0) [[unlikely]] {
        SpinForClaim(sync_state, cur);
      }
      const u64 waiters = cur & kWaiterMask;
      const u64 epoch = (cur & kEpochMask) + kSyncEpochStep;
      const u64 flags = signaled ? ((waiters == 0 || manual_reset.load(std::memory_order_relaxed))
                                        ? (kMaybeSignaled | kDefSignaled)
                                        : kMaybeSignaled)
                                 : 0ull;
      next = epoch | waiters | flags;
    } while (!sync_state.compare_exchange_weak(cur, next, std::memory_order_seq_cst,
                                               std::memory_order_relaxed));
  }
};

}  // namespace rex::kernel
