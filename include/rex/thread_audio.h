// SPDX-License-Identifier: 0BSD
/**
 * Scheduling class for the threads that produce sound.
 *
 * Kept out of rex/platform/thread.h on purpose: that header reaches the recompiled game's
 * precompiled header, and a declaration added there rebuilds all of the recompiled code.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <rex/platform.h>

namespace rex::platform {
class Thread;
}  // namespace rex::platform

namespace rex::thread {

// Puts a thread (null = the calling one) in the scheduling class for real-time audio work (the
// threads that produce each sound block before the device asks for it), as `policy` says
// (runtime.audio_thread_policy): "realtime" (Mach time-constraint policy), "fifo" (SCHED_FIFO 47)
// or "off". A no-op where the platform has no such class or the policy is "off". Returns what was
// done, for the log.
REX_API std::string SetThreadAudioPriority(std::string_view policy,
                                           rex::platform::Thread* thread = nullptr);

// ---- Audio feeders: guest threads woken by the audio render pass to produce sound buffers ----
//
// On Xbox 360 hardware, each guest thread owns a hardware thread and the audio render pass runs
// strictly every 256 samples (5.333 ms). On a general-purpose host OS, a producer thread can be
// descheduled mid-handoff (for example between submitting a voice buffer and updating its own
// slot state). A guest thread that waits on a kernel object signalled from the audio render pass
// is tracked automatically as an audio feeder; before invoking the next render callback, the audio
// worker holds briefly if any feeder is stalled outside a guest wait.

// Marks the calling thread as inside a blocking guest kernel wait (a safe point for a feeder).
// Stores no pointers on the stack so transplanted savepoint stacks remain safe across processes.
class REX_API GuestWaitScope {
 public:
  GuestWaitScope();
  ~GuestWaitScope();
  GuestWaitScope(const GuestWaitScope&) = delete;
  GuestWaitScope& operator=(const GuestWaitScope&) = delete;
};

// Marks whether the calling thread is currently running guest audio callbacks (the Audio Worker).
REX_API void SetAudioDispatchThread(bool active = true);
REX_API bool OnAudioDispatchThread();

// Marks the calling thread as an audio feeder (idempotent and cheap once registered).
REX_API void NoteAudioFeeder();
// Unregisters the calling thread as an audio feeder on thread exit.
REX_API void ReleaseAudioFeeder();

struct AudioHoldResult {
  uint32_t held_us = 0;  // time spent waiting
  uint32_t stalled = 0;  // feeders still stalled when the hold ended
  bool expired = false;  // cap_us elapsed with at least one feeder still stalled
};

// Waits until no registered audio feeder is stalled outside a guest wait, `cap_us` elapses, or
// `should_stop(stop_ctx)` returns true. Fast-paths with a single atomic load when all feeders are
// inside a guest wait, and does not sleep when a feeder is actively advancing on a core.
REX_API AudioHoldResult HoldForAudioFeeders(uint32_t cap_us,
                                            bool (*should_stop)(void*) = nullptr,
                                            void* stop_ctx = nullptr);
// Returns the number of currently registered live audio feeders.
REX_API size_t AudioFeederCount();

// True if `name` starts with one of the comma-separated prefixes in `list`. Spaces around each
// entry are ignored, and so are empty entries; an empty list matches nothing.
inline bool NameMatchesPrefixList(std::string_view name, std::string_view list) {
  while (!list.empty()) {
    const size_t comma = list.find(',');
    std::string_view entry = list.substr(0, comma);
    list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1);
    const size_t first = entry.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
      continue;
    }
    entry = entry.substr(first, entry.find_last_not_of(" \t") - first + 1);
    if (name.starts_with(entry)) {
      return true;
    }
  }
  return false;
}

}  // namespace rex::thread
