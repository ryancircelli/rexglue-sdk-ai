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

#include <rex/types.h>

#include <atomic>
#include <condition_variable>
#include <mutex>

namespace rex::kernel {

/** The detector's state machine, free of clocks and sleeps so it can be tested. One per thread. */
struct SpinTracker {
  struct Config {
    u32 gap_ns = 200000;   /**< Two polls closer than this (without our sleeps) are one spin. */
    u32 threshold = 32;    /**< Polls in a spin before the first backoff. */
    u32 step_us = 10;      /**< Each further poll sleeps this much longer than the last ... */
    u32 max_sleep_us = 200; /**< ... up to this. */
  };
  u64 last_end_ns = 0; /**< When the previous poll returned, after any sleep of ours. */
  u32 run = 0;         /**< Polls in the current spin. */

  /** A poll starts at now_ns. Returns how long to sleep in microseconds, 0 to just poll. */
  u32 OnPoll(u64 now_ns, const Config& config);
  /** The poll, and any sleep, finished at now_ns. */
  void OnReturn(u64 now_ns) { last_end_ns = now_ns; }
};

/**
 * Where a spinning thread sleeps. Park waits up to the given time; Kick ends one park early. A game
 * that declares where it publishes work (manifest hook rex_guest_work_posted) wakes an idle worker as
 * soon as there is something to take, so its pollers can sleep long without adding latency.
 */
class PollPark {
 public:
  /** Sleeps up to us microseconds, or until a Kick. */
  void Park(u32 us);
  /** Ends one park, if a thread is parked. One relaxed load when none is. */
  void Kick();
  u32 parked() const { return parked_.load(std::memory_order_relaxed); }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  u64 kicks_ = 0;
  std::atomic<u32> parked_{0};
};

/**
 * Called by the guest's poll paths. Cheap when spin_wait.backoff is off; sleeps the calling thread
 * when the detector says it is spinning.
 */
void NoteGuestPoll();

}  // namespace rex::kernel

/** Manifest [[midasm_hook]] targets (see thread_spin.cpp). */
void rex_guest_poll();
void rex_guest_work_posted();
