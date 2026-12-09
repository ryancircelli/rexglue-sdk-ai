// SPDX-License-Identifier: 0BSD
/**
 * Scheduling class for the threads that produce sound.
 *
 * Kept out of rex/platform/thread.h on purpose: that header reaches the recompiled game's
 * precompiled header, and a declaration added there rebuilds all of the recompiled code.
 */
#pragma once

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
