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

#include <chrono>

#include <rex/logging/log_category.h>
#include <rex/kernel/object/event_object.h>
#include <rex/platform/sync.h>
#include <rex/thread_audio.h>

namespace rex::kernel {

EventObject::EventObject(bool manual_reset_in, bool initial_state) : manual_reset(manual_reset_in) {
  event = manual_reset ? rex::platform::Event::CreateManualResetEvent(initial_state)
                       : rex::platform::Event::CreateAutoResetEvent(initial_state);
  REX_ASSERT(event != nullptr);
  sync_state.store(initial_state ? (kMaybeSignaled | kDefSignaled) : 0u, std::memory_order_relaxed);
}

EventObject::EventObject(const X_DISPATCH_HEADER& header) {
  switch (header.type) {
    case 0x00:
      manual_reset = true;
      break;
    case 0x01:
      manual_reset = false;
      break;
    default:
      REX_ASSERT_ALWAYS();
      return;
  }
  const bool initial_state = header.signal_state ? true : false;
  event = manual_reset ? rex::platform::Event::CreateManualResetEvent(initial_state)
                       : rex::platform::Event::CreateAutoResetEvent(initial_state);
  REX_ASSERT(event != nullptr);
  sync_state.store(initial_state ? (kMaybeSignaled | kDefSignaled) : 0u, std::memory_order_relaxed);
}

void EventObject::Query(u32* out_type, u32* out_state) {
  if (out_type) {
    *out_type = manual_reset ? 0x00 : 0x01;
  }
  if (out_state) {
    const u64 state = sync_state.load(std::memory_order_seq_cst);
    if ((state & kDefSignaled) != 0) {
      *out_state = 1;
      return;
    }
    if ((state & kMaybeSignaled) == 0) {
      *out_state = 0;
      return;
    }
    const u64 before = BeginClearTransition();
    rex::platform::Event* host = event.get();
    auto result = rex::platform::Wait(host, false, std::chrono::milliseconds(0));
    if (result == rex::platform::WaitResult::kSuccess) {
      *out_state = 1;
      if (!manual_reset.load(std::memory_order_relaxed)) {
        const u64 started = BeginSignalTransition();
        host->Set();
        FinishSignalTransition(started);
      }
    } else {
      *out_state = 0;
      FinishClearTransition(before);
    }
  }
}

i32 EventObject::Set() {
  if (rex::thread::OnAudioDispatchThread()) {
    signalled_from_audio.store(true, std::memory_order_relaxed);
  }
  if (guest_header) {
    // Stored before the host signal, so FollowGuestHeader never sees this signal with a zero.
    guest_header->signal_state = 1;
  }
  // Single-word atomic observation: only skip when both definitely signaled AND zero waiters
  // hold simultaneously (no TOCTOU window).
  const u64 cur = sync_state.load(std::memory_order_seq_cst);
  if ((cur & (kDefSignaled | kWaiterMask)) == kDefSignaled) {
    return 1;
  }
  const u64 started = BeginSignalTransition();
  event->Set();
  FinishSignalTransition(started);
  return 1;
}

i32 EventObject::Pulse() {
  if (rex::thread::OnAudioDispatchThread()) {
    signalled_from_audio.store(true, std::memory_order_relaxed);
  }
  const u64 cur = sync_state.load(std::memory_order_seq_cst);
  if ((cur & kWaiterMask) == 0 && (cur & (kMaybeSignaled | kDefSignaled)) == 0) {
    return 1;
  }
  const u64 started = BeginClearTransition();
  if ((started & kWaiterMask) == 0) {
    event->Reset();
  } else {
    event->Pulse();
  }
  FinishClearTransition(started);
  return 1;
}

i32 EventObject::Reset() {
  if (guest_header) {
    guest_header->signal_state = 0;
  }
  const u64 cur = sync_state.load(std::memory_order_seq_cst);
  if ((cur & (kMaybeSignaled | kDefSignaled | kWaiterMask)) == 0) {
    return 1;
  }
  const u64 started = BeginClearTransition();
  event->Reset();
  FinishClearTransition(started);
  return 1;
}

void EventObject::FollowGuestHeader() {
  if (!guest_header || guest_header->signal_state != 0) {
    return;
  }
  const u64 cur = sync_state.load(std::memory_order_seq_cst);
  if ((cur & (kMaybeSignaled | kDefSignaled)) == 0) {
    return;
  }
  // Clear kDefSignaled before probing so a concurrent Set() cannot assume the host event
  // remained signaled while we may consume an auto-reset signal.
  const u64 before = BeginClearTransition();
  rex::platform::Event* host = event.get();
  if (rex::platform::Wait(host, false, std::chrono::milliseconds(0)) !=
      rex::platform::WaitResult::kSuccess) {
    FinishClearTransition(before);
    return;
  }
  // The probe consumed an auto reset signal: give it back when a Set stored a one meanwhile.
  if (guest_header->signal_state != 0) {
    if (!manual_reset) {
      const u64 started = BeginSignalTransition();
      host->Set();
      FinishSignalTransition(started);
    }
  } else if (manual_reset) {
    const u64 started = BeginClearTransition();
    host->Reset();
    FinishClearTransition(started);
  } else {
    FinishClearTransition(before);
  }
}

}  // namespace rex::kernel
