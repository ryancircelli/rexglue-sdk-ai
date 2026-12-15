/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "hid/sdl3/sdl3_input_driver.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#if REX_PLATFORM_IOS
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#endif

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/logging/log_category.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/hid/touch_input_c.h>
#include <rex/platform.h>
#include <rex/platform/file.h>
#include <rex/settings_registry.h>

#include "hid/pad_snapshot.h"
#include "hid/touch_normalize.h"

namespace rex::hid::sdl3 {

namespace {

constexpr u32 kRumbleDurationMs = 0xFFFF;
constexpr size_t kMaxEventsBeforeFlush = 64;

constexpr u8 kSubtypeGamepad = 0x01;
constexpr u8 kSubtypeWheel = 0x02;
constexpr u8 kSubtypeArcadeStick = 0x03;
constexpr u8 kSubtypeFlightStick = 0x04;
constexpr u8 kSubtypeDancePad = 0x05;
constexpr u8 kSubtypeGuitar = 0x06;
constexpr u8 kSubtypeDrumKit = 0x08;
constexpr u8 kSubtypeArcadePad = 0x13;
constexpr u16 kCapsWireless = 0x0002;
constexpr u16 kCapsNoNavigation = 0x0010;
constexpr u16 kSupportedButtons = 0xF3FF | kPadGuide;
constexpr PadDeviceID kTouchSlot0DeviceID{0x7F000001u};
constexpr size_t kMaxFastSlots = 16;
constexpr size_t kInvalidSlot = static_cast<size_t>(-1);

PadState TouchSnapshotToPad(const RexTouchInputSnapshot& snap) {
  return detail::NormalizeTouchControls(snap.buttons, snap.left_trigger, snap.right_trigger,
                                        snap.left_stick_x, snap.left_stick_y, snap.right_stick_x,
                                        snap.right_stick_y);
}

PadState MergeTouchSnapshotWithPad(const PadState& physical, const RexTouchInputSnapshot& snap) {
  if (!snap.active) {
    return physical;
  }
  return detail::MergePadStates(physical, TouchSnapshotToPad(snap));
}

PadCapabilities MakeSDLGamepadCapabilities(u8 subtype, u16 flags) {
  PadCapabilities caps{};
  caps.subtype = subtype;
  caps.flags = flags;
  caps.supported.buttons = kSupportedButtons;
  caps.supported.left_trigger = 0xFF;
  caps.supported.right_trigger = 0xFF;
  caps.supported.thumb_lx = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_ly = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_rx = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_ry = static_cast<i16>(0xFFFFu);
  caps.motors.left_motor = 0xFFFF;
  caps.motors.right_motor = 0xFFFF;
  return caps;
}

Error NotConnected() {
  return Error(ErrorCategory::kNotFound, "the pad disconnected");
}

bool NameContainsCI(const char* name, std::string_view needle) {
  if (!name || needle.empty()) {
    return false;
  }
  const std::string_view haystack(name);
  return std::search(
             haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == static_cast<unsigned char>(b);
             }) != haystack.end();
}

u8 SDLTypeToSubtype(SDL_JoystickType type, const char* name) {
  switch (type) {
    case SDL_JOYSTICK_TYPE_GAMEPAD:
      if (NameContainsCI(name, "guitar")) {
        return kSubtypeGuitar;
      }
      if (NameContainsCI(name, "drum")) {
        return kSubtypeDrumKit;
      }
      if (NameContainsCI(name, "wheel")) {
        return kSubtypeWheel;
      }
      if (NameContainsCI(name, "dancepad") || NameContainsCI(name, "dance pad")) {
        return kSubtypeDancePad;
      }
      if (NameContainsCI(name, "flightstick") || NameContainsCI(name, "flight stick") ||
          NameContainsCI(name, "hotas")) {
        return kSubtypeFlightStick;
      }
      if (NameContainsCI(name, "arcadepad") || NameContainsCI(name, "arcade pad")) {
        return kSubtypeArcadePad;
      }
      if (NameContainsCI(name, "arcade")) {
        return kSubtypeArcadeStick;
      }
      return kSubtypeGamepad;
    case SDL_JOYSTICK_TYPE_WHEEL:
      return kSubtypeWheel;
    case SDL_JOYSTICK_TYPE_ARCADE_STICK:
      return kSubtypeArcadeStick;
    case SDL_JOYSTICK_TYPE_FLIGHT_STICK:
      return kSubtypeFlightStick;
    case SDL_JOYSTICK_TYPE_DANCE_PAD:
      return kSubtypeDancePad;
    case SDL_JOYSTICK_TYPE_GUITAR:
      return kSubtypeGuitar;
    case SDL_JOYSTICK_TYPE_DRUM_KIT:
      return kSubtypeDrumKit;
    case SDL_JOYSTICK_TYPE_ARCADE_PAD:
      return kSubtypeArcadePad;
    default:
      return kSubtypeGamepad;
  }
}

u8 GamepadSubtype(SDL_Gamepad* gamepad) {
  return SDLTypeToSubtype(SDL_GetJoystickType(SDL_GetGamepadJoystick(gamepad)),
                          SDL_GetGamepadName(gamepad));
}

PadType ToPadType(SDL_GamepadType type) {
  switch (type) {
    case SDL_GAMEPAD_TYPE_STANDARD:
      return PadType::kStandard;
    case SDL_GAMEPAD_TYPE_XBOX360:
      return PadType::kX360;
    case SDL_GAMEPAD_TYPE_XBOXONE:
      return PadType::kXOne;
    case SDL_GAMEPAD_TYPE_PS3:
      return PadType::kPS3;
    case SDL_GAMEPAD_TYPE_PS4:
      return PadType::kPS4;
    case SDL_GAMEPAD_TYPE_PS5:
      return PadType::kPS5;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
      return PadType::kSwitchPro;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
      return PadType::kSwitchJoyCon;
    default:
      return PadType::kUnknown;
  }
}

i32 GetXInputSlot([[maybe_unused]] SDL_Gamepad* gamepad) {
#if REX_PLATFORM_WIN32
  constexpr i32 kXInputSlotCount = 4;
  const char* path = SDL_GetGamepadPath(gamepad);
  if (path && std::string_view(path).starts_with("XInput#")) {
    const int index = SDL_GetGamepadPlayerIndex(gamepad);
    if (index >= 0 && index < kXInputSlotCount) {
      return index;
    }
  }
#endif
  return -1;
}

}  // namespace

struct SDL3InputDriver::State {
  struct Controller {
    SDL_Gamepad* sdl = nullptr;
    SDL_JoystickID instance_id = 0;
    PadDeviceID id = kInvalidPadDeviceID;
    PadState state;
    i32 xinput_slot = -1;
    // SDL buttons down (bit per SDL_GamepadButton): several share one XInput bit (paddles, misc, touchpad).
    u32 sdl_buttons_down = 0;
    size_t fast_slot = kInvalidSlot;
  };

  struct FastSlot {
    std::atomic<u64> seq{0};
    std::atomic<u64> id{0};
    std::atomic<u64> packed_lo{0};
    std::atomic<u32> packed_hi{0};
  };

  IDriverContext* context = nullptr;
  std::atomic<u64> revision{1};
  std::atomic<bool> running{false};
  std::atomic<bool> pump_queued{false};
  std::atomic<size_t> controller_count{0};  // mirrors controllers.size() so polls need no lock
  std::atomic<i64> last_pump_ns{0};
  std::atomic<size_t> unflushed{0};
  std::atomic<bool> has_pending{false};

  std::mutex event_mutex;
  std::vector<SDL_Event> pending;

  std::mutex mutex;
  std::vector<SDL_Event> drain_scratch;
  std::vector<Controller> controllers;
  u64 next_id = 1;

  std::array<FastSlot, kMaxFastSlots> fast_slots{};
  std::array<bool, kMaxFastSlots> fast_slot_used{};
  std::atomic<u64> first_controller_id{0};
  std::atomic<bool> overflow_slots{false};

  std::atomic<bool> events_up{false};
  std::atomic<bool> gamepad_up{false};

  static bool EventWatch(void* userdata, SDL_Event* event);
  void HandleEvent(const SDL_Event& event);
  void DrainPendingLocked();
  void DrainPendingEvents();
  std::unique_lock<std::mutex> DrainAndLock();
  void ProcessEventLocked(const SDL_Event& event);
  void PublishSlotLocked(size_t slot_index, PadDeviceID id, const PadState& pad) noexcept;
  void ClearAllFastSlotsLocked() noexcept;
  size_t AllocFastSlotLocked() noexcept;
  void UpdateFirstControllerLocked() noexcept;
  bool TryReadFastSlot(PadDeviceID target, PadState& out) const noexcept;
  void OnJoystickAddedLocked(const SDL_Event& event);
  void OnGamepadAddedLocked(const SDL_Event& event);
  void OnGamepadRemovedLocked(const SDL_Event& event);
  void OnAxisLocked(const SDL_Event& event);
  void OnButtonLocked(const SDL_Event& event);
  Controller* FindByInstance(SDL_JoystickID instance);
  Controller* FindByID(PadDeviceID id);
  void QueuePump(const std::shared_ptr<State>& self);
};

bool SDL3InputDriver::State::EventWatch(void* userdata, SDL_Event* event) {
  if (!userdata || !event) {
    return false;
  }
  const auto type = event->type;
  if (type < SDL_EVENT_JOYSTICK_AXIS_MOTION || type >= SDL_EVENT_FINGER_DOWN) {
    return false;
  }
  static_cast<State*>(userdata)->HandleEvent(*event);
  return false;
}

void SDL3InputDriver::State::HandleEvent(const SDL_Event& event) {
  // SDL's queue is never polled and can reach 3.5 MB, so flush it every 64 events.
  if (++unflushed > kMaxEventsBeforeFlush) {
    SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_FINGER_DOWN - 1);
    unflushed = 0;
  }
  if (event.type == SDL_EVENT_GAMEPAD_ADDED || event.type == SDL_EVENT_GAMEPAD_REMOVED) {
    ++revision;
  }
  std::lock_guard<std::mutex> guard(event_mutex);
  pending.push_back(event);
  has_pending.store(true, std::memory_order_release);
}

void SDL3InputDriver::State::DrainPendingLocked() {
  if (!has_pending.load(std::memory_order_acquire)) {
    return;
  }
  drain_scratch.clear();
  {
    std::lock_guard<std::mutex> guard(event_mutex);
    drain_scratch.swap(pending);
    has_pending.store(false, std::memory_order_relaxed);
  }
  for (const SDL_Event& event : drain_scratch) {
    ProcessEventLocked(event);
  }
  drain_scratch.clear();
}

void SDL3InputDriver::State::DrainPendingEvents() {
  std::lock_guard<std::mutex> guard(mutex);
  DrainPendingLocked();
}

std::unique_lock<std::mutex> SDL3InputDriver::State::DrainAndLock() {
  std::unique_lock<std::mutex> guard(mutex);
  DrainPendingLocked();
  return guard;
}

void SDL3InputDriver::State::PublishSlotLocked(size_t slot_index, PadDeviceID id,
                                               const PadState& pad) noexcept {
  if (slot_index >= kMaxFastSlots) {
    return;
  }
  FastSlot& slot = fast_slots[slot_index];
  const u64 seq = slot.seq.load(std::memory_order_relaxed);
  slot.seq.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  slot.id.store(id.value, std::memory_order_relaxed);
  slot.packed_lo.store(detail::PackPadLo(pad), std::memory_order_relaxed);
  slot.packed_hi.store(detail::PackPadHi(pad), std::memory_order_relaxed);
  slot.seq.store(seq + 2, std::memory_order_release);
}

void SDL3InputDriver::State::ClearAllFastSlotsLocked() noexcept {
  for (size_t i = 0; i < kMaxFastSlots; ++i) {
    fast_slot_used[i] = false;
    PublishSlotLocked(i, kInvalidPadDeviceID, PadState{});
  }
  first_controller_id.store(0, std::memory_order_release);
  overflow_slots.store(false, std::memory_order_release);
}

size_t SDL3InputDriver::State::AllocFastSlotLocked() noexcept {
  for (size_t i = 0; i < kMaxFastSlots; ++i) {
    if (!fast_slot_used[i]) {
      fast_slot_used[i] = true;
      return i;
    }
  }
  return kInvalidSlot;
}

void SDL3InputDriver::State::UpdateFirstControllerLocked() noexcept {
  first_controller_id.store(controllers.empty() ? 0 : controllers.front().id.value,
                            std::memory_order_release);
  bool any_overflow = false;
  for (Controller& c : controllers) {
    if (c.fast_slot == kInvalidSlot) {
      c.fast_slot = AllocFastSlotLocked();
      if (c.fast_slot != kInvalidSlot) {
        PublishSlotLocked(c.fast_slot, c.id, c.state);
      } else {
        any_overflow = true;
      }
    }
  }
  overflow_slots.store(any_overflow, std::memory_order_release);
}

bool SDL3InputDriver::State::TryReadFastSlot(PadDeviceID target, PadState& out) const noexcept {
  for (const FastSlot& slot : fast_slots) {
    if (slot.id.load(std::memory_order_acquire) != target.value) {
      continue;
    }
    for (;;) {
      const u64 s1 = slot.seq.load(std::memory_order_acquire);
      if ((s1 & 1u) != 0) {
        continue;
      }
      const u64 id_val = slot.id.load(std::memory_order_relaxed);
      const u64 lo = slot.packed_lo.load(std::memory_order_relaxed);
      const u32 hi = slot.packed_hi.load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      if (slot.seq.load(std::memory_order_relaxed) == s1) {
        if (id_val != target.value) {
          break;
        }
        out = detail::UnpackPad(lo, hi);
        return true;
      }
    }
  }
  return false;
}

void SDL3InputDriver::State::ProcessEventLocked(const SDL_Event& event) {
  switch (event.type) {
    case SDL_EVENT_JOYSTICK_ADDED:
      OnJoystickAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_ADDED:
      OnGamepadAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      OnGamepadRemovedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      OnAxisLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      OnButtonLocked(event);
      break;
    default:
      break;
  }
}

void SDL3InputDriver::State::OnJoystickAddedLocked(const SDL_Event& event) {
  const SDL_JoystickID id = event.jdevice.which;
  const char* name = SDL_GetJoystickNameForID(id);
  const bool is_gamepad = SDL_IsGamepad(id);
  REXHID_DEBUG("SDL JoystickAdded: \"{}\", VendorID(0x{:04X}), ProductID(0x{:04X}), mapped({})",
               name ? name : "?", SDL_GetJoystickVendorForID(id), SDL_GetJoystickProductForID(id),
               is_gamepad);
  if (!is_gamepad) {
    REXHID_WARN(
        "SDL JoystickAdded: \"{}\" has no gamepad mapping, so it will not be usable. Add "
        "one to the file named by hid.sdl.mappings_file.",
        name ? name : "?");
  }
}

void SDL3InputDriver::State::OnGamepadAddedLocked(const SDL_Event& event) {
  SDL_Gamepad* gamepad = SDL_OpenGamepad(event.gdevice.which);
  if (!gamepad) {
    REXHID_WARN("SDL: cannot open gamepad: {}", SDL_GetError());
    return;
  }
  Controller controller;
  controller.sdl = gamepad;
  controller.instance_id = SDL_GetJoystickID(SDL_GetGamepadJoystick(gamepad));
  controller.id = PadDeviceID{next_id++};
  controller.xinput_slot = GetXInputSlot(gamepad);
  controller.fast_slot = AllocFastSlotLocked();
  REXHID_DEBUG("SDL GamepadAdded: \"{}\", VendorID(0x{:04X}), ProductID(0x{:04X}), slot {}",
               SDL_GetGamepadName(gamepad), SDL_GetGamepadVendor(gamepad),
               SDL_GetGamepadProduct(gamepad), controller.xinput_slot);
  if (controller.xinput_slot < 0 && SDL_GetGamepadPlayerIndex(gamepad) < 0) {
    i32 free_index = 0;
    while (std::ranges::any_of(controllers, [free_index](const Controller& other) {
      return SDL_GetGamepadPlayerIndex(other.sdl) == free_index;
    })) {
      ++free_index;
    }
    SDL_SetGamepadPlayerIndex(gamepad, free_index);
  }
  if (controller.fast_slot != kInvalidSlot) {
    PublishSlotLocked(controller.fast_slot, controller.id, controller.state);
  }
  controllers.push_back(controller);
  controller_count = controllers.size();
  UpdateFirstControllerLocked();
}

void SDL3InputDriver::State::OnGamepadRemovedLocked(const SDL_Event& event) {
  Controller* controller = FindByInstance(event.gdevice.which);
  if (!controller) {
    REXHID_WARN("SDL GamepadRemoved: ignored, instance {} not in use.", event.gdevice.which);
    return;
  }
  const size_t freed_slot = controller->fast_slot;
  SDL_RumbleGamepad(controller->sdl, 0, 0, 0);
  SDL_CloseGamepad(controller->sdl);
  controllers.erase(controllers.begin() + (controller - controllers.data()));
  controller_count = controllers.size();
  if (freed_slot != kInvalidSlot) {
    fast_slot_used[freed_slot] = false;
    PublishSlotLocked(freed_slot, kInvalidPadDeviceID, PadState{});
  }
  UpdateFirstControllerLocked();
}

void SDL3InputDriver::State::OnAxisLocked(const SDL_Event& event) {
  Controller* controller = FindByInstance(event.gaxis.which);
  if (!controller) {
    return;
  }
  PadState& pad = controller->state;
  switch (event.gaxis.axis) {
    case SDL_GAMEPAD_AXIS_LEFTX:
      pad.thumb_lx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_LEFTY:
      pad.thumb_ly = static_cast<i16>(~event.gaxis.value);
      break;
    case SDL_GAMEPAD_AXIS_RIGHTX:
      pad.thumb_rx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_RIGHTY:
      pad.thumb_ry = static_cast<i16>(~event.gaxis.value);
      break;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
      pad.left_trigger = static_cast<u8>(event.gaxis.value >> 7);
      break;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
      pad.right_trigger = static_cast<u8>(event.gaxis.value >> 7);
      break;
    default:
      return;
  }
  PublishSlotLocked(controller->fast_slot, controller->id, pad);
}

void SDL3InputDriver::State::OnButtonLocked(const SDL_Event& event) {
  static constexpr std::array<u16, 21> kButtonLookup = {
      kPadA,
      kPadB,
      kPadX,
      kPadY,
      kPadBack,
      kPadGuide,
      kPadStart,
      kPadLeftThumb,
      kPadRightThumb,
      kPadLeftShoulder,
      kPadRightShoulder,
      kPadDPadUp,
      kPadDPadDown,
      kPadDPadLeft,
      kPadDPadRight,
      kPadGuide,
      kPadY,
      kPadB,
      kPadX,
      kPadA,
      kPadGuide,
  };
  static_assert(SDL_GAMEPAD_BUTTON_SOUTH == 0);
  static_assert(SDL_GAMEPAD_BUTTON_DPAD_RIGHT == 14);

  Controller* controller = FindByInstance(event.gbutton.which);
  if (!controller || event.gbutton.button >= kButtonLookup.size()) {
    return;
  }
  const u32 bit = 1u << event.gbutton.button;
  if (event.gbutton.down) {
    controller->sdl_buttons_down |= bit;
  } else {
    controller->sdl_buttons_down &= ~bit;
  }
  // Rebuilt from held SDL buttons only, so releasing a paddle does not drop a shared face button.
  u16 buttons = 0;
  for (u32 remaining = controller->sdl_buttons_down; remaining != 0; remaining &= remaining - 1) {
    buttons = static_cast<u16>(buttons | kButtonLookup[static_cast<size_t>(std::countr_zero(remaining))]);
  }
  controller->state.buttons = buttons;
  PublishSlotLocked(controller->fast_slot, controller->id, controller->state);
}

SDL3InputDriver::State::Controller* SDL3InputDriver::State::FindByInstance(
    SDL_JoystickID instance) {
  for (Controller& controller : controllers) {
    if (controller.instance_id == instance) {
      return &controller;
    }
  }
  return nullptr;
}

SDL3InputDriver::State::Controller* SDL3InputDriver::State::FindByID(PadDeviceID id) {
  for (Controller& controller : controllers) {
    if (controller.id == id) {
      return &controller;
    }
  }
  return nullptr;
}

void SDL3InputDriver::State::QueuePump(const std::shared_ptr<State>& self) {
  if (!running.load(std::memory_order_relaxed) || !events_up.load(std::memory_order_relaxed) ||
      pump_queued.load(std::memory_order_relaxed) ||
      pump_queued.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  context->PostToUIThread([self]() {
    SDL_PumpEvents();
    self->pump_queued.store(false, std::memory_order_release);
  });
}

SDL3InputDriver::SDL3InputDriver() : SettingOwner("hid.sdl") {}

std::string_view SDL3InputDriver::GetName() const {
  return "sdl3";
}

Result<void> SDL3InputDriver::Initialize(IDriverContext& context) {
  REX_TRY_VOID(context.GetSettingsRegistry().Register(*this));

  state_ = std::make_shared<State>();
  state_->context = &context;
  state_->running = true;

  std::filesystem::path mappings = mappings_file.Get();
  const Result<void> ran =
      context.RunOnUIThread([state = state_, mappings = std::move(mappings)]() {
        if (!state->running) {
          return;
        }
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
        // Test runs set SDL_JOYSTICK_HIDAPI=0 / SDL_HIDAPI_LIBUSB=0 so no real USB device is ever opened. The
        // driver specific Xbox 360 hints below would switch HIDAPI back on past the master switch, so when either
        // variable is set by the caller we set none of them.
        if (!std::getenv("SDL_JOYSTICK_HIDAPI") && !std::getenv("SDL_HIDAPI_LIBUSB")) {
          SDL_SetHint(SDL_HINT_HIDAPI_LIBUSB, "1");
          // Keep the whitelist on: libusb then opens only the devices in SDL's libusb-required list, which
          // patches/sdl3-xbox360w-libusb-whitelist.patch extends with the Xbox 360 wireless receivers. With it off,
          // libusb opens every USB HID device (keyboards, mouse dongles).
          SDL_SetHint(SDL_HINT_HIDAPI_LIBUSB_WHITELIST, "1");
          SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX_360, "1");
          SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX_360_WIRELESS, "1");
        }
#elif REX_PLATFORM_IOS
        // Embedded iOS host (SwiftUI) owns UIApplicationMain; mark SDL ready before any subsystem init.
        SDL_SetMainReady();
        // iOS uses Apple's GameController framework (GCController) via SDL3 for Bluetooth/MFi pads;
        // raw libusb USB HID access is unavailable on iOS.
        SDL_SetHint(SDL_HINT_HIDAPI_LIBUSB, "0");
#endif
        // Minimized/unfocused test runs (virtual test pad) must still get pad events.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
          REXHID_ERROR("SDL: failed to init events subsystem: {}", SDL_GetError());
          return;
        }
        state->events_up = true;
        state->pending.reserve(64);
        state->drain_scratch.reserve(64);
        SDL_AddEventWatch(&State::EventWatch, state.get());

        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
          REXHID_ERROR("SDL: failed to init gamepad subsystem: {}", SDL_GetError());
          return;
        }
        state->gamepad_up = true;
        ++state->revision;

        if (!mappings.empty()) {
          const std::filesystem::path path =
              mappings.is_relative() ? rex::platform::GetExecutableFolder() / mappings : mappings;
          if (!std::filesystem::exists(path)) {
            REXHID_WARN("SDL GameControllerDB: file '{}' does not exist.", path.string());
          } else {
            const int count = SDL_AddGamepadMappingsFromFile(path.string().c_str());
            if (count < 0) {
              REXHID_ERROR("SDL GameControllerDB: error loading file '{}': {}.", path.string(),
                           SDL_GetError());
            } else {
              REXHID_INFO("SDL GameControllerDB: loaded {} mappings.", count);
            }
          }
        }
        REXHID_INFO("SDL input driver initialized");
      });
  if (!ran) {
    state_->running = false;
    state_.reset();
    context.GetSettingsRegistry().Unregister(*this);
    return ran;
  }
  return {};
}

void SDL3InputDriver::Shutdown() {
  if (!state_) {
    return;
  }
  state_->running = false;
  state_->context->GetSettingsRegistry().Unregister(*this);
  std::shared_ptr<State> state = std::move(state_);
  const Result<void> ran = state->context->RunOnUIThread([state]() {
    {
      std::lock_guard<std::mutex> guard(state->mutex);
      for (State::Controller& controller : state->controllers) {
        SDL_RumbleGamepad(controller.sdl, 0, 0, 0);  // never leave a pad stuck vibrating
        SDL_CloseGamepad(controller.sdl);
      }
      state->controllers.clear();
      state->controller_count = 0;
      state->ClearAllFastSlotsLocked();
    }
    rex_touch_input_notify_rumble(0, 0, 0);  // stop the Taptic Engine too
    if (state->gamepad_up) {
      SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
      state->gamepad_up = false;
    }
    if (state->events_up) {
      SDL_RemoveEventWatch(&State::EventWatch, state.get());
      SDL_QuitSubSystem(SDL_INIT_EVENTS);
      state->events_up = false;
    }
  });
  if (!ran) {
    REXHID_WARN("SDL input was not stopped, {}", ran.error().message);
  }
}

u64 SDL3InputDriver::GetDeviceRevision() const {
  if (!state_) {
    return 0;
  }
#if REX_PLATFORM_IOS
  // Touch-only play: pumping SDL on the iOS main thread 60 times a second only competes with touch
  // delivery, so poll for a hot-plugged pad at 4 Hz until one is connected.
  constexpr i64 kTouchOnlyPumpIntervalNs = 250'000'000;
  const i64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  if (state_->controller_count.load() == 0) {
    i64 last = state_->last_pump_ns.load(std::memory_order_relaxed);
    if (now - last >= kTouchOnlyPumpIntervalNs &&
        state_->last_pump_ns.compare_exchange_strong(last, now)) {
      state_->QueuePump(state_);
    }
  } else {
    state_->QueuePump(state_);
  }
#else
  state_->QueuePump(state_);
#endif
  return state_->revision.load() + rex_touch_input_revision();
}

void SDL3InputDriver::EnumerateDevices(std::vector<PadDevice>& out) {
  out.clear();
  if (!state_) {
    return;
  }
  if (state_->gamepad_up) {
    state_->QueuePump(state_);
    auto guard = state_->DrainAndLock();
    for (const State::Controller& controller : state_->controllers) {
      SDL_Gamepad* sdl = controller.sdl;
      PadDevice device;
      device.id = controller.id;
      const char* name = SDL_GetGamepadName(sdl);
      device.name = name ? name : "";
      device.info.type = ToPadType(SDL_GetGamepadType(sdl));
      device.info.vendor = SDL_GetGamepadVendor(sdl);
      device.info.product = SDL_GetGamepadProduct(sdl);
      device.identity.xinput_slot = controller.xinput_slot;
      device.identity.vendor = device.info.vendor;
      device.identity.product = device.info.product;
      const char* serial = SDL_GetGamepadSerial(sdl);
      device.identity.serial = serial ? serial : "";
      const char* path = SDL_GetGamepadPath(sdl);
      device.identity.path = path ? path : "";
      out.push_back(std::move(device));
    }
  }
  if (out.empty() && rex_touch_input_read(nullptr) != 0) {
    PadDevice device{};
    device.id = kTouchSlot0DeviceID;
    device.name = "Virtual Touch Controller";
    device.info.type = PadType::kX360;
    device.identity.xinput_slot = 0;
    device.identity.path = "touch://virtual-0";
    device.identity.local = true;
    out.push_back(std::move(device));
  }
}

Result<PadState> SDL3InputDriver::GetDeviceState(PadDeviceID id) {
  if (!state_) {
    return std::unexpected(NotConnected());
  }
  if (id == kTouchSlot0DeviceID) {
    if (rex_touch_input_read(nullptr) == 0) {
      return std::unexpected(NotConnected());
    }
    RexTouchInputSnapshot snap{};
    if (!rex_touch_input_read(&snap)) {
      return std::unexpected(NotConnected());
    }
    return TouchSnapshotToPad(snap);
  }
  if (!state_->gamepad_up.load(std::memory_order_acquire)) {
    return std::unexpected(NotConnected());
  }
  state_->QueuePump(state_);
  if (state_->has_pending.load(std::memory_order_acquire)) {
    state_->DrainPendingEvents();
  }
  if (!state_->overflow_slots.load(std::memory_order_acquire)) {
    PadState pad{};
    if (!state_->TryReadFastSlot(id, pad)) {
      return std::unexpected(NotConnected());
    }
    if (id.value == state_->first_controller_id.load(std::memory_order_acquire) &&
        rex_touch_input_read(nullptr) != 0) {
      RexTouchInputSnapshot snap{};
      if (rex_touch_input_read(&snap)) {
        return MergeTouchSnapshotWithPad(pad, snap);
      }
    }
    return pad;
  }
  auto guard = state_->DrainAndLock();
  const State::Controller* controller = state_->FindByID(id);
  if (!controller) {
    return std::unexpected(NotConnected());
  }
  if (!state_->controllers.empty() && controller == &state_->controllers.front() &&
      rex_touch_input_read(nullptr) != 0) {
    RexTouchInputSnapshot snap{};
    if (rex_touch_input_read(&snap)) {
      return MergeTouchSnapshotWithPad(controller->state, snap);
    }
  }
  return controller->state;
}

Result<PadCapabilities> SDL3InputDriver::GetDeviceCapabilities(PadDeviceID id) {
  if (!state_) {
    return std::unexpected(NotConnected());
  }
  if (id == kTouchSlot0DeviceID) {
    if (!rex_touch_input_read(nullptr)) {
      return std::unexpected(NotConnected());
    }
    return MakeSDLGamepadCapabilities(kSubtypeGamepad, 0);
  }
  if (!state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  state_->QueuePump(state_);
  auto guard = state_->DrainAndLock();
  const State::Controller* controller = state_->FindByID(id);
  if (!controller) {
    return std::unexpected(NotConnected());
  }

  SDL_Gamepad* sdl = controller->sdl;
  SDL_Joystick* joystick = SDL_GetGamepadJoystick(sdl);
  u16 flags = 0;
  if (SDL_GetJoystickConnectionState(joystick) == SDL_JOYSTICK_CONNECTION_WIRELESS) {
    flags |= kCapsWireless;
  } else {
    const SDL_PowerState power = SDL_GetJoystickPowerInfo(joystick, nullptr);
    if (power == SDL_POWERSTATE_ON_BATTERY || power == SDL_POWERSTATE_CHARGING ||
        power == SDL_POWERSTATE_CHARGED) {
      flags |= kCapsWireless;
    }
  }
  static constexpr std::array<SDL_GamepadButton, 6> kNavButtons = {
      SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,      SDL_GAMEPAD_BUTTON_DPAD_UP,
      SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
  };
  for (SDL_GamepadButton button : kNavButtons) {
    if (!SDL_GamepadHasButton(sdl, button)) {
      flags |= kCapsNoNavigation;
      break;
    }
  }

  return MakeSDLGamepadCapabilities(GamepadSubtype(sdl), flags);
}

Result<void> SDL3InputDriver::SetDeviceVibration(PadDeviceID id, const PadVibration& vibration) {
  if (!state_) {
    return std::unexpected(NotConnected());
  }
  if (id == kTouchSlot0DeviceID) {
    if (!rex_touch_input_read(nullptr)) {
      return std::unexpected(NotConnected());
    }
    rex_touch_input_set_vibration(vibration.left_motor, vibration.right_motor);
    return {};
  }
  if (!state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  state_->QueuePump(state_);
  auto guard = state_->DrainAndLock();
  const State::Controller* controller = state_->FindByID(id);
  if (!controller) {
    return std::unexpected(NotConnected());
  }
  if (!SDL_RumbleGamepad(controller->sdl, vibration.left_motor, vibration.right_motor,
                         kRumbleDurationMs)) {
    return Err(ErrorCategory::kPlatform, "the pad refused the vibration");
  }
  return {};
}

std::string_view SDL3InputProvider::GetName() const {
  return "rexhid-sdl3";
}

Result<void> SDL3InputProvider::Connect(IInterfaceFactory&) {
  rex::memory::SetTagName(rex::hid::kHID, "HID");
  return {};
}

void SDL3InputProvider::Disconnect() {}

Result<void> SDL3InputProvider::Init() {
  return Ok();
}

void SDL3InputProvider::Shutdown() {}

namespace {

std::unique_ptr<IDriver> CreateSDL3() {
  return std::make_unique<SDL3InputDriver>();
}

constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kInput, "sdl3", {}, &CreateSDL3}};

}  // namespace

std::span<const DriverRegistration> SDL3InputProvider::GetDrivers() const {
  return kDrivers;
}

}  // namespace rex::hid::sdl3

REX_DECLARE_MODULE(rex::hid::sdl3::SDL3InputProvider)
