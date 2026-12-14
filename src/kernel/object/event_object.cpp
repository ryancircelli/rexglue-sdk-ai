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
}

void EventObject::Query(u32* out_type, u32* out_state) {
  if (out_type) {
    *out_type = manual_reset ? 0x00 : 0x01;
  }
  if (out_state) {
    rex::platform::Event* host = event.get();
    auto result = rex::platform::Wait(host, false, std::chrono::milliseconds(0));
    if (result == rex::platform::WaitResult::kSuccess) {
      *out_state = 1;
      host->Set();
    } else {
      *out_state = 0;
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
  event->Set();
  return 1;
}

i32 EventObject::Pulse() {
  if (rex::thread::OnAudioDispatchThread()) {
    signalled_from_audio.store(true, std::memory_order_relaxed);
  }
  event->Pulse();
  return 1;
}

i32 EventObject::Reset() {
  if (guest_header) {
    guest_header->signal_state = 0;
  }
  event->Reset();
  return 1;
}

void EventObject::FollowGuestHeader() {
  if (!guest_header || guest_header->signal_state != 0) {
    return;
  }
  rex::platform::Event* host = event.get();
  if (rex::platform::Wait(host, false, std::chrono::milliseconds(0)) !=
      rex::platform::WaitResult::kSuccess) {
    return;
  }
  // The probe consumed an auto reset signal: give it back when a Set stored a one meanwhile.
  if (guest_header->signal_state != 0) {
    if (!manual_reset) {
      host->Set();
    }
  } else if (manual_reset) {
    host->Reset();
  }
}

}  // namespace rex::kernel
