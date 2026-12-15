// SPDX-License-Identifier: 0BSD
/**
 * Spin-wait detection for guest threads.
 *
 * On the console every guest thread has a hardware thread of its own, so a loop that polls
 * (NtYieldExecution, a wait with a zero timeout, a zero delay) until something happens costs
 * nothing. On the host the same loop takes a core from threads that have work. A thread that makes
 * poll calls back to back, with only a few microseconds of other work between them, is spinning:
 * after a run of such calls the poll sleeps a short, growing time; the first call after a real gap
 * of other work starts over. No title list is needed.
 */
#pragma once

#include <rex/platform.h>
#include <rex/types.h>

#include <atomic>

namespace rex::kernel {

/** The detector's state machine, free of clocks and sleeps so it can be tested. One per thread. */
struct SpinTracker {
  struct Config {
    u32 gap_ns = 200000;    /**< Two polls closer than this (without our sleeps) are one spin. */
    u32 threshold = 12;     /**< Polls in a spin before the first backoff. */
    u32 step_us = 10;       /**< Each further poll sleeps this much longer than the last ... */
    u32 max_sleep_us = 500; /**< ... up to this. */
  };
  u64 last_end_ns = 0; /**< When the previous poll returned, after any sleep of ours. */
  u32 run = 0;         /**< Polls in the current spin. */

  /** A poll starts at now_ns. Returns how long to sleep in microseconds, 0 to just poll. */
  u32 OnPoll(u64 now_ns, const Config& config);
  /** The poll, and any sleep, finished at now_ns. */
  void OnReturn(u64 now_ns) { last_end_ns = now_ns; }
};

/**
 * A generation shared by work publishers and workers. A worker samples it before retrying guest
 * work, and can only park if the generation is still current at its next poll.
 */
class PollPark {
 public:
  u64 generation() const;
  void Park(u32 us, u64 seen);
  /** Advances the generation and wakes parked waiters if any were present. Returns true if woke. */
  bool Kick();

 private:
  alignas(std::atomic_ref<u64>::required_alignment) u64 generation_ = 0;
};

/**
 * Wake guest threads parked in spin-wait backoff (NtYieldExecution, zero-timeout waits/delays,
 * or rex_guest_poll). Skips OS wake syscalls when no thread is parked.
 */
void WakeGuestPolls();

/**
 * Called by the guest's poll paths (NtYieldExecution, zero-timeout waits, zero delays). Cheap
 * when spin_wait.backoff is off or the thread is not spinning; adaptively parks on the shared
 * PollPark when the detector says the thread is spinning, waking promptly on WakeGuestPolls() or
 * when the bounded sleep cap expires.
 */
void NoteGuestPoll();

/** Resets the calling thread's spin-wait tracker state (for deterministic unit tests). */
void ResetThreadSpinState();

}  // namespace rex::kernel

/** Manifest [[midasm_hook]] targets (see thread_spin.cpp). */
REX_KERNEL_API void rex_guest_poll();
REX_KERNEL_API void rex_guest_work_posted();
REX_KERNEL_API void rex_guest_acquire_fence();
REX_KERNEL_API void rex_guest_check_relaunch();
