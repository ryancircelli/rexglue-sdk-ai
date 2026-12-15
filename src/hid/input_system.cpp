#include "hid/input_system.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <shared_mutex>

#include <rex/chrono.h>
#include <rex/instance_env.h>
#include <rex/input_keys.h>
#include <rex/logging/log_category.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/utility.h>

#include "hid/binding_set.h"
#include "hid/input_internal.h"
#include "hid/input_record.h"
#include "hid/key_capture.h"
#include "hid/pad_snapshot.h"

namespace rex::hid {

using detail::Device;
using detail::DeviceKey;

namespace {

Error NotFound(const char* what) {
  return Error(ErrorCategory::kNotFound, what);
}

u32 ButtonBit(MouseButton button) {
  return 1u << static_cast<u32>(button);
}

struct Listener {
  MoveOnlyFunction<void(u32, bool)> fn;
  std::recursive_mutex call;
  bool alive = true;
};

struct ListenerList {
  std::mutex mutex;
  std::vector<std::shared_ptr<Listener>> list;
};

struct ConnectionEvent {
  u32 user;
  bool connected;
};

struct ConnectionEventBatch {
  std::array<ConnectionEvent, detail::kMaxUsers> items{};
  size_t count = 0;

  bool empty() const noexcept { return count == 0; }
  void push_back(ConnectionEvent event) noexcept {
    if (count < items.size()) {
      items[count++] = event;
    }
  }
  const ConnectionEvent* begin() const noexcept { return items.data(); }
  const ConnectionEvent* end() const noexcept { return items.data() + count; }
};

struct alignas(64) UserPollState {
  std::atomic<u64> seq{0};
  std::atomic<u64> last_lo{0};
  std::atomic<u32> last_hi{0};
  std::atomic<u64> last_sig{0};
  std::atomic<u32> packet{0};
  std::atomic<bool> guide_was_down{false};
  std::atomic<u16> consumed{0};
  std::mutex update_mutex;
};

}  // namespace

namespace {

// REX_INSTANCE as a number 0..15, else -1.
int ParseCopy(const char* text, int low, int high) {
  if (!text || !*text) return -1;
  char* end = nullptr;
  const long value = std::strtol(text, &end, 10);
  return *end || value < low || value > high ? -1 : int(value);
}

// With REX_INSTANCE set every copy of the game sees every pad on the machine; keep the pads this copy claims.
// Claims live in a file the copies share (REX_PAD_CLAIMS_FILE, default <tmp>/rex-pad-claims-v1.txt; the launcher
// deletes it before starting the copies).
void KeepClaimedPads(std::vector<detail::Device>& seen, std::vector<detail::PadClaim>& memory, u32 limit) {
  const int copy = ParseCopy(rex::InstanceEnv(), 0, 15);
  if (copy < 0) return;
  const int count = ParseCopy(rex::InstanceCountEnv(), 1, 16);
  const u32 copies = u32(count > copy ? count : copy + 1);
  std::vector<std::string> keys;
  for (const detail::Device& device : seen)
    keys.push_back(device.synthetic || device.pad.identity.local ? std::string{}
                                                                 : detail::PadClaimKey(device.pad.identity));
  const std::filesystem::path file = [] {
    if (const char* path = std::getenv("REX_PAD_CLAIMS_FILE")) return std::filesystem::path(path);
    std::error_code ec;
    return std::filesystem::temp_directory_path(ec) / "rex-pad-claims-v1.txt";
  }();
  std::vector<bool> mine;
  if (!detail::ClaimPadsInFile(file, keys, u32(copy), copies, limit, mine)) {
    REXHID_WARN("Pad claims file {} unusable; this copy decides alone.", file.string());
    mine = detail::ClaimPads(memory, keys, u32(copy), copies, limit);
  }
  for (size_t i = seen.size(); i-- > 0;)
    if (!seen[i].synthetic && !seen[i].pad.identity.local && !mine[i]) seen.erase(seen.begin() + ptrdiff_t(i));
}

}  // namespace

struct InputSystem::State {
  explicit State(InputSystem& system)
      : owner(system),
        listeners(std::make_shared<ListenerList>()),
        bindings(detail::kKeyBindDescs, "hid"),
        keyboard_mouse(
            std::make_unique<detail::KeyboardMousePad>(system.GetSettings(), bindings, focused)) {}

  InputSystem& owner;
  std::shared_mutex topology_mutex;
  std::shared_ptr<ListenerList> listeners;
  InputRing ring;  // what the title read, for Report a Glitch

  hid::BindingSet bindings;
  std::unique_ptr<detail::KeyboardMousePad> keyboard_mouse;
  detail::IdlePad idle;
  std::vector<rex::hid::IInputDriver*> sources;
  u32 keyboard_mouse_source = 0;
  u32 idle_source = 0;
  bool started = false;

  std::vector<u64> revisions;
  bool stale = true;
  std::vector<detail::Device> devices;
  std::vector<detail::Device> left;  // pads that disconnected, oldest first, for their reconnect
  std::vector<detail::PadClaim> claims;  // only when the shared claim file can't be used
  std::array<std::vector<detail::DeviceKey>, detail::kMaxUsers> users;
  std::array<u64, detail::kMaxUsers> user_signatures{};
  detail::ActiveDeviceTracker active;
  std::array<detail::KeystrokeSynth, detail::kMaxUsers> synth;
  std::array<bool, detail::kMaxUsers> connected{};
  std::array<UserPollState, detail::kMaxUsers> user_poll{};
  std::atomic<i32> ui_blocks{0};
  std::atomic<bool> title_read_logged{false};
  std::atomic<u8> guide_press_mask{0};
  std::shared_ptr<ListenerList> guide_listeners = std::make_shared<ListenerList>();

  std::atomic<bool> focused{true};
  std::atomic<bool> captured{true};
  std::array<std::atomic<u64>, 4> keys{};
  std::atomic<u32> buttons{0};
  std::atomic<f32> x{0.0f};
  std::atomic<f32> y{0.0f};
  std::atomic<u32> width{0};
  std::atomic<u32> height{0};
  std::atomic<bool> has_position{false};
  std::atomic<bool> moved{false};
  std::atomic<f32> motion_dx{0.0f};
  std::atomic<f32> motion_dy{0.0f};
  std::atomic<i32> wheel_accum{0};
  std::atomic<f32> wheel_remainder{0.0f};
  std::atomic<i32> wheel_taken{0};
  std::atomic<PointerMode> requested_mode{PointerMode::kFree};
  std::mutex pointer_mutex;
  MoveOnlyFunction<void()> pointer_listener;
  u64 pointer_serial = 0;

  bool IsActive() const {
    return focused.load(std::memory_order_relaxed) && captured.load(std::memory_order_relaxed);
  }

  bool IsDevicesFreshLocked() const;
  void RefreshDevicesLocked(ConnectionEventBatch& events);
  const detail::Device* FindDeviceLocked(const detail::DeviceKey& key) const;
  bool ChooseDeviceLocked(u32 user, detail::DeviceKey& out) const;
  Result<rex::hid::PadState> ReadRawShared(u32 user, bool mask_guide = true);
  void FireGuidePresses();
  Result<InputSystem::PadReading> ReadUserShared(u32 user, bool* state_changed = nullptr);
  void UpdateConnectionsLocked(ConnectionEventBatch& events);
  void Fire(const ConnectionEventBatch& events) const;
};

const detail::Device* InputSystem::State::FindDeviceLocked(const detail::DeviceKey& key) const {
  for (const detail::Device& device : devices) {
    if (device.key == key) {
      return &device;
    }
  }
  return nullptr;
}

bool InputSystem::State::IsDevicesFreshLocked() const {
  if (stale || revisions.size() != sources.size()) {
    return false;
  }
  for (size_t i = 0; i < sources.size(); ++i) {
    if (revisions[i] != sources[i]->GetDeviceRevision()) {
      return false;
    }
  }
  return true;
}

void InputSystem::State::RefreshDevicesLocked(ConnectionEventBatch& events) {
  if (IsDevicesFreshLocked()) {
    return;
  }
  revisions.resize(sources.size());
  for (size_t i = 0; i < sources.size(); ++i) {
    revisions[i] = sources[i]->GetDeviceRevision();
  }
  stale = false;

  std::vector<detail::Device> seen;
  std::vector<rex::hid::PadDevice> enumerated;
  for (u32 source = 0; source < sources.size(); ++source) {
    const bool is_keyboard_mouse = source == keyboard_mouse_source;
    const bool is_idle = source == idle_source;
    const bool synthetic = is_keyboard_mouse || is_idle;
    enumerated.clear();
    sources[source]->EnumerateDevices(enumerated);
    for (rex::hid::PadDevice& pad : enumerated) {
      if (!synthetic && std::ranges::any_of(seen, [&](const detail::Device& kept) {
            return !kept.synthetic && detail::IsSamePad(kept.pad.identity, pad.identity);
          })) {
        continue;
      }
      detail::Device device;
      device.key = {source, pad.id};
      device.synthetic = synthetic;
      device.counts =
          is_idle ? false : (is_keyboard_mouse ? !keyboard_mouse->IsPassthrough() : true);
      device.pad = std::move(pad);
      seen.push_back(std::move(device));
    }
  }

  KeepClaimedPads(seen, claims, u32(owner.GetSettings().instance_pads.Get()));
  detail::AssignOrdinals(devices, seen, left, owner.GetSettings().remember_slots.Get());
  for (const detail::Device& old : devices) {
    if (std::ranges::none_of(seen,
                             [&](const detail::Device& device) { return device.key == old.key; })) {
      active.Forget(old.key);
    }
  }
  devices = std::move(seen);
  users = detail::AssignUsers(devices, owner.GetSettings().shared_pads.Get());
  for (u32 user = 0; user < detail::kMaxUsers; ++user) {
    u64 signature = 0xCBF29CE484222325ull;
    for (const detail::DeviceKey& key : users[user]) {
      signature =
          (signature ^ ((static_cast<u64>(key.source) << 32) ^ key.id.value)) * 0x100000001B3ull;
    }
    user_signatures[user] = signature;
  }
  UpdateConnectionsLocked(events);
}

void InputSystem::State::UpdateConnectionsLocked(ConnectionEventBatch& events) {
  for (u32 user = 0; user < detail::kMaxUsers; ++user) {
    bool now = false;
    for (const detail::DeviceKey& key : users[user]) {
      const detail::Device* device = FindDeviceLocked(key);
      now = now || (device != nullptr && device->counts);
    }
    if (now == connected[user]) {
      continue;
    }
    connected[user] = now;
    if (now) {
      REXHID_INFO("New controller connected to user {}.", user);
    } else {
      REXHID_INFO("Controller disconnected from user {}.", user);
      user_poll[user].consumed.store(0, std::memory_order_release);
    }
    events.push_back({user, now});
  }
}

bool InputSystem::State::ChooseDeviceLocked(u32 user, detail::DeviceKey& out) const {
  if (user >= detail::kMaxUsers || users[user].empty()) {
    return false;
  }
  detail::DeviceKey chosen;
  if (active.GetActive(user, chosen) &&
      std::ranges::find(users[user], chosen) != users[user].end()) {
    out = chosen;
    return true;
  }
  out = users[user].front();
  return true;
}

Result<rex::hid::PadState> InputSystem::State::ReadRawShared(u32 user, bool mask_guide) {
  if (user >= detail::kMaxUsers || users[user].empty()) {
    return std::unexpected(NotFound("no pad is assigned to the user"));
  }
  rex::hid::PadState merged;
  bool any = false;
  for (const detail::DeviceKey& key : users[user]) {
    auto state = sources[key.source]->GetDeviceState(key.id);
    if (!state) {
      continue;
    }
    if (key.source == keyboard_mouse_source && !IsActive()) {
      *state = rex::hid::PadState{};
    }
    active.Observe(user, key, *state);
    if (!any) {
      merged = *state;
      any = true;
    } else {
      detail::MergeInto(merged, *state);
    }
  }
  if (!any) {
    return std::unexpected(NotFound("no device answers for the user"));
  }
  const auto& settings = owner.GetSettings();
  const bool guide_down = (merged.buttons & rex::hid::kPadGuide) != 0;
  const bool title_gets_guide = settings.guide_button.Get();
  auto& was_down_atom = user_poll[user].guide_was_down;
  if (was_down_atom.load(std::memory_order_relaxed) != guide_down) {
    const bool was_down = was_down_atom.exchange(guide_down, std::memory_order_acq_rel);
    if (!title_gets_guide && guide_down && !was_down) {
      guide_press_mask.fetch_or(static_cast<u8>(1u << user), std::memory_order_release);
    }
  }
  if (!title_gets_guide && mask_guide) {
    merged.buttons = static_cast<u16>(merged.buttons & ~rex::hid::kPadGuide);
  }
  const f64 shared_deadzone = settings.stick_deadzone.Get();
  const f64 left_deadzone = std::max(shared_deadzone, settings.left_stick_deadzone.Get());
  const f64 right_deadzone = std::max(shared_deadzone, settings.right_stick_deadzone.Get());
  detail::ApplyDeadzones(merged, left_deadzone, right_deadzone);
  return merged;
}

Result<InputSystem::PadReading> InputSystem::State::ReadUserShared(u32 user, bool* state_changed) {
  auto raw = ReadRawShared(user);
  if (!raw) {
    return std::unexpected(raw.error());
  }
  rex::hid::PadState state = *raw;
  UserPollState& up = user_poll[user];
  if (ui_blocks.load(std::memory_order_acquire) > 0) {
    state = {};
  } else {
    u16 consumed_mask = up.consumed.load(std::memory_order_acquire);
    if (consumed_mask != 0) {
      u16 next = static_cast<u16>(consumed_mask & state.buttons);
      while (next != consumed_mask &&
             !up.consumed.compare_exchange_weak(consumed_mask, next, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
        next = static_cast<u16>(consumed_mask & state.buttons);
      }
      state.buttons = static_cast<u16>(state.buttons & ~next);
    }
  }
  const u64 signature = user_signatures[user];
  const u64 lo = detail::PackPadLo(state);
  const u32 hi = detail::PackPadHi(state);

  // Lock-free seqlock fast path when neither inputs nor device topology changed.
  const u64 s1 = up.seq.load(std::memory_order_acquire);
  if (s1 != 0 && (s1 & 1u) == 0) {
    const u64 r_lo = up.last_lo.load(std::memory_order_relaxed);
    const u32 r_hi = up.last_hi.load(std::memory_order_relaxed);
    const u64 r_sig = up.last_sig.load(std::memory_order_relaxed);
    const u32 r_pkt = up.packet.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (up.seq.load(std::memory_order_relaxed) == s1 && r_lo == lo && r_hi == hi &&
        r_sig == signature) {
      return InputSystem::PadReading{r_pkt, state};
    }
  }

  std::lock_guard update_lock(up.update_mutex);
  const u64 seq = up.seq.load(std::memory_order_relaxed);
  const bool primed = seq != 0;
  const bool same_state = primed && up.last_lo.load(std::memory_order_relaxed) == lo &&
                          up.last_hi.load(std::memory_order_relaxed) == hi;
  const bool same_sig = primed && up.last_sig.load(std::memory_order_relaxed) == signature;
  u32 pkt = up.packet.load(std::memory_order_relaxed);
  if (!same_state || !same_sig) {
    ++pkt;
    up.seq.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    up.last_lo.store(lo, std::memory_order_relaxed);
    up.last_hi.store(hi, std::memory_order_relaxed);
    up.last_sig.store(signature, std::memory_order_relaxed);
    up.packet.store(pkt, std::memory_order_relaxed);
    up.seq.store(seq + 2, std::memory_order_release);
  }
  if (state_changed && !same_state) {
    *state_changed = true;
  }
  return InputSystem::PadReading{pkt, state};
}

void InputSystem::State::Fire(const ConnectionEventBatch& events) const {
  if (events.empty()) {
    return;
  }
  std::vector<std::shared_ptr<Listener>> snapshot;
  {
    std::lock_guard lock(listeners->mutex);
    snapshot = listeners->list;
  }
  for (const ConnectionEvent& event : events) {
    for (const std::shared_ptr<Listener>& listener : snapshot) {
      std::lock_guard call(listener->call);
      if (listener->alive) {
        listener->fn(event.user, event.connected);
      }
    }
  }
}

void InputSystem::State::FireGuidePresses() {
  if (guide_press_mask.load(std::memory_order_acquire) == 0) {
    return;
  }
  const u8 mask = guide_press_mask.exchange(0, std::memory_order_acq_rel);
  if (mask == 0) {
    return;
  }
  std::vector<std::shared_ptr<Listener>> snapshot;
  {
    std::lock_guard lock(guide_listeners->mutex);
    snapshot = guide_listeners->list;
  }
  for (u32 user = 0; user < detail::kMaxUsers; ++user) {
    if ((mask & (1u << user)) == 0) {
      continue;
    }
    for (const std::shared_ptr<Listener>& listener : snapshot) {
      std::lock_guard call(listener->call);
      if (listener->alive) {
        listener->fn(user, true);
      }
    }
  }
}

rex::hid::InputSettings::InputSettings() : SettingOwner("hid") {}

InputSystem::InputSystem() : state_(std::make_unique<State>(*this)) {}

InputSystem::~InputSystem() = default;

hid::IBindingSet& InputSystem::GetKeyBindings() {
  return state_->bindings;
}

std::unique_ptr<hid::IBindingSet> InputSystem::CreateBindingSet(
    std::span<const hid::BindingConfig> configs, std::string_view scope) {
  return std::make_unique<hid::BindingSet>(configs, scope);
}

std::unique_ptr<hid::IKeyCapture> InputSystem::CreateKeyCapture(hid::KeyCaptureConfig config) {
  return std::make_unique<hid::KeyCapture>(*this, config);
}

Result<KeyChord> InputSystem::ParseKeyChord(std::string_view text) const {
  return rex::ParseKeyChord(text);
}

std::string InputSystem::FormatKeyChord(KeyChord chord) const {
  return rex::KeyChordToString(chord);
}

VirtualKey InputSystem::ParseVirtualKey(std::string_view name) const {
  return ::rex::ParseVirtualKey(name);
}

std::string InputSystem::VirtualKeyToString(VirtualKey key) const {
  return ::rex::VirtualKeyToString(key);
}

Result<InputSource> InputSystem::ParseInputSource(std::string_view text) const {
  return ::rex::ParseInputSource(text);
}

std::string InputSystem::InputSourceToString(const InputSource& source) const {
  return ::rex::InputSourceToString(source);
}

Result<void> InputSystem::RegisterBindings(ISettingsRegistry& settings) {
  State& state = *state_;
  Result<void> registered = state.bindings.Register(settings);
  if (registered) {
    state.keyboard_mouse->RefreshBinds();
  }
  return registered;
}

void InputSystem::UnregisterBindings() {
  state_->bindings.Unregister();
}

Result<void> InputSystem::Start(std::span<rex::hid::IInputDriver* const> selected) {
  State& state = *state_;
  state.keyboard_mouse->RefreshBinds();
  std::unique_lock lock(state.topology_mutex);
  state.sources.assign(selected.begin(), selected.end());
  state.keyboard_mouse_source = static_cast<u32>(state.sources.size());
  state.sources.push_back(state.keyboard_mouse.get());
  state.idle_source = static_cast<u32>(state.sources.size());
  state.sources.push_back(&state.idle);
  state.stale = true;
  state.started = true;
  return {};
}

void InputSystem::Stop() {
  State& state = *state_;
  std::unique_lock lock(state.topology_mutex);
  state.sources.clear();
  state.devices.clear();
  state.users = {};
  state.user_signatures = {};
  state.revisions.clear();
  state.connected = {};
  state.guide_press_mask.store(0, std::memory_order_relaxed);
  state.started = false;
}

Result<InputSystem::PadReading> InputSystem::GetState(u32 user) {
  State& state = *state_;
  ConnectionEventBatch events;
  Result<PadReading> result = std::unexpected(NotFound("input is not started"));
  bool should_record_ring = false;
  {
    std::shared_lock shared(state.topology_mutex);
    if (state.started) {
      if (!state.IsDevicesFreshLocked()) {
        shared.unlock();
        {
          std::unique_lock unique(state.topology_mutex);
          if (state.started) {
            state.RefreshDevicesLocked(events);
          }
        }
        shared.lock();
      }
      if (state.started) {
        result = state.ReadUserShared(user, &should_record_ring);
      }
    }
  }
  if (result && !state.title_read_logged.load(std::memory_order_relaxed) &&
      !state.title_read_logged.exchange(true, std::memory_order_relaxed)) {
    // The Guide button is only seen while the title reads pads; gate.py guide waits for this line.
    REXHID_INFO("[hid] title reads pad input; the Guide button opens the Guide from now on");
  }
  if (should_record_ring && result && user < detail::kMaxUsers) {
    const rex::hid::PadState& pad = result->state;
    state.ring.Record({.ms = ProcessMs(), .user = user, .buttons = pad.buttons,
                       .lt = pad.left_trigger, .rt = pad.right_trigger, .lx = pad.thumb_lx,
                       .ly = pad.thumb_ly, .rx = pad.thumb_rx, .ry = pad.thumb_ry});
  }
  state.Fire(events);
  state.FireGuidePresses();
  return result;
}

std::string InputSystem::RecentInputText(u32 window_ms) {
  return SamplesToText(state_->ring.Window(ProcessMs(), window_ms));
}

Result<rex::hid::PadState> InputSystem::GetUIState(u32 user) {
  State& state = *state_;
  ConnectionEventBatch events;
  Result<rex::hid::PadState> result = std::unexpected(NotFound("input is not started"));
  {
    std::shared_lock shared(state.topology_mutex);
    if (state.started) {
      if (!state.IsDevicesFreshLocked()) {
        shared.unlock();
        {
          std::unique_lock unique(state.topology_mutex);
          if (state.started) {
            state.RefreshDevicesLocked(events);
          }
        }
        shared.lock();
      }
      if (state.started) {
        result = state.ReadRawShared(user, false);
      }
    }
  }
  state.Fire(events);
  state.FireGuidePresses();
  return result;
}

ScopeGuard InputSystem::OnGuidePress(MoveOnlyFunction<void(u32 user)> fn) {
  auto entry = std::make_shared<Listener>();
  entry->fn = [fn = std::move(fn)](u32 user, bool) mutable { fn(user); };
  std::shared_ptr<ListenerList> listeners = state_->guide_listeners;
  {
    std::lock_guard lock(listeners->mutex);
    listeners->list.push_back(entry);
  }
  return ScopeGuard([listeners, entry] {
    {
      std::lock_guard lock(listeners->mutex);
      std::erase(listeners->list, entry);
    }
    std::lock_guard call(entry->call);
    entry->alive = false;
  });
}

Result<rex::hid::PadCapabilities> InputSystem::GetCapabilities(u32 user) {
  State& state = *state_;
  ConnectionEventBatch events;
  Result<rex::hid::PadCapabilities> result =
      std::unexpected(NotFound("no pad is assigned to the user"));
  {
    std::unique_lock lock(state.topology_mutex);
    if (state.started) {
      state.RefreshDevicesLocked(events);
      detail::DeviceKey chosen;
      if (state.ChooseDeviceLocked(user, chosen)) {
        result = state.sources[chosen.source]->GetDeviceCapabilities(chosen.id);
        if (result && !settings_.guide_button.Get()) {
          result->supported.buttons =
              static_cast<u16>(result->supported.buttons & ~rex::hid::kPadGuide);
        }
      }
    }
  }
  state.Fire(events);
  return result;
}

Result<void> InputSystem::SetVibration(u32 user, const rex::hid::PadVibration& motors) {
  State& state = *state_;
  ConnectionEventBatch events;
  Result<void> result = std::unexpected(NotFound("no pad is assigned to the user"));
  {
    std::unique_lock lock(state.topology_mutex);
    if (state.started) {
      state.RefreshDevicesLocked(events);
      rex::hid::PadVibration applied = motors;
      if (!settings_.vibration.Get()) {
        applied = {};
      }
      bool any_pad = false;
      bool any_synthetic = false;
      bool pad_rumbled = false;
      Error pad_error = NotFound("no pad is assigned to the user");
      if (user < detail::kMaxUsers) {
        for (const detail::DeviceKey& key : state.users[user]) {
          const detail::Device* device = state.FindDeviceLocked(key);
          if (device == nullptr) {
            continue;
          }
          auto set = state.sources[key.source]->SetDeviceVibration(key.id, applied);
          if (device->synthetic) {
            any_synthetic = true;
            continue;
          }
          any_pad = true;
          if (set) {
            pad_rumbled = true;
          } else {
            pad_error = set.error();
          }
        }
      }
      if (any_pad) {
        result = pad_rumbled ? Result<void>{} : Result<void>(std::unexpected(pad_error));
      } else if (any_synthetic) {
        result = {};
      }
    }
  }
  state.Fire(events);
  return result;
}

Result<rex::hid::PadKeystroke> InputSystem::GetKeystroke(u32 user, KeystrokeSource sources) {
  State& state = *state_;
  ConnectionEventBatch events;
  Result<rex::hid::PadKeystroke> result = std::unexpected(NotFound("no keystroke is waiting"));
  {
    std::unique_lock lock(state.topology_mutex);
    if (state.started) {
      state.RefreshDevicesLocked(events);
      const u32 first = user == kAnyUser ? 0 : user;
      const u32 last = user == kAnyUser ? detail::kMaxUsers : user + 1;
      for (u32 candidate = first; candidate < last && candidate < detail::kMaxUsers && !result;
           ++candidate) {
        const bool has_keyboard =
            std::ranges::any_of(state.users[candidate], [&](const detail::DeviceKey& key) {
              return key.source == state.keyboard_mouse_source;
            });
        if (has_keyboard && HasFlags(sources, KeystrokeSource::kKeyboard)) {
          result = state.keyboard_mouse->TakeKeystroke();
        }
        if (!result && HasFlags(sources, KeystrokeSource::kPad)) {
          auto reading = state.ReadUserShared(candidate);
          if (reading) {
            result = state.synth[candidate].Next(reading->state, Clock::GetGuestUptimeMillis());
          }
        }
        if (result) {
          result->user = static_cast<u8>(candidate);
        }
      }
    }
  }
  state.Fire(events);
  return result;
}

Result<rex::hid::PadInfo> InputSystem::GetPadInfo(u32 user) {
  State& state = *state_;
  ConnectionEventBatch events;
  Result<rex::hid::PadInfo> result = std::unexpected(NotFound("no pad is assigned to the user"));
  {
    std::unique_lock lock(state.topology_mutex);
    if (state.started && user < detail::kMaxUsers) {
      state.RefreshDevicesLocked(events);
      detail::DeviceKey chosen;
      const bool has_chosen = state.ChooseDeviceLocked(user, chosen);
      const detail::Device* first_pad = nullptr;
      for (const detail::DeviceKey& key : state.users[user]) {
        const detail::Device* device = state.FindDeviceLocked(key);
        if (device == nullptr || device->synthetic) {
          continue;
        }
        if (has_chosen && key == chosen) {
          first_pad = device;
          break;
        }
        if (first_pad == nullptr) {
          first_pad = device;
        }
      }
      if (first_pad != nullptr) {
        result = first_pad->pad.info;
      }
    }
  }
  state.Fire(events);
  return result;
}

ScopeGuard InputSystem::OnConnectionChange(MoveOnlyFunction<void(u32 user, bool connected)> fn) {
  auto entry = std::make_shared<Listener>();
  entry->fn = std::move(fn);
  std::shared_ptr<ListenerList> listeners = state_->listeners;
  {
    std::lock_guard lock(listeners->mutex);
    listeners->list.push_back(entry);
  }
  return ScopeGuard([listeners, entry] {
    {
      std::lock_guard lock(listeners->mutex);
      std::erase(listeners->list, entry);
    }
    std::lock_guard call(entry->call);
    entry->alive = false;
  });
}

void InputSystem::AcquireUIBlock() {
  state_->ui_blocks.fetch_add(1);
}

void InputSystem::ReleaseUIBlock() {
  State& state = *state_;
  ConnectionEventBatch events;
  {
    std::unique_lock lock(state.topology_mutex);
    if (state.started) {
      state.RefreshDevicesLocked(events);
      for (u32 user = 0; user < detail::kMaxUsers; ++user) {
        if (auto raw = state.ReadRawShared(user)) {
          state.user_poll[user].consumed.fetch_or(raw->buttons, std::memory_order_acq_rel);
        }
      }
    }
    state.ui_blocks.fetch_sub(1, std::memory_order_acq_rel);
  }
  state.Fire(events);
}

void InputSystem::OnInputEvent(InputEvent& event) {
  using Type = InputEvent::Type;
  State& state = *state_;
  InputEvent forwarded = event;
  switch (event.type) {
    case Type::kKeyDown:
    case Type::kKeyUp: {
      const auto index = static_cast<u16>(event.key);
      if (index < 256) {
        const u64 bit = u64{1} << (index & 63);
        if (event.type == Type::kKeyDown) {
          state.keys[index >> 6].fetch_or(bit, std::memory_order_relaxed);
        } else {
          state.keys[index >> 6].fetch_and(~bit, std::memory_order_relaxed);
        }
      }
      break;
    }
    case Type::kButtonDown:
      state.buttons.fetch_or(ButtonBit(event.button), std::memory_order_relaxed);
      break;
    case Type::kButtonUp:
      state.buttons.fetch_and(~ButtonBit(event.button), std::memory_order_relaxed);
      break;
    case Type::kMotion: {
      const bool locked =
          state.focused.load(std::memory_order_relaxed) &&
          state.captured.load(std::memory_order_relaxed) &&
          (state.keyboard_mouse->IsPointerLockWanted() ||
           state.requested_mode.load(std::memory_order_relaxed) == PointerMode::kLocked);
      if (locked) {
        state.motion_dx.fetch_add(event.dx, std::memory_order_relaxed);
        state.motion_dy.fetch_add(event.dy, std::memory_order_relaxed);
      } else {
        const f32 previous_x = state.x.exchange(event.x, std::memory_order_relaxed);
        const f32 previous_y = state.y.exchange(event.y, std::memory_order_relaxed);
        const bool had_position = state.has_position.exchange(true, std::memory_order_relaxed);
        forwarded.dx = had_position ? event.x - previous_x : 0.0f;
        forwarded.dy = had_position ? event.y - previous_y : 0.0f;
        if (!had_position || forwarded.dx != 0.0f || forwarded.dy != 0.0f) {
          state.moved.store(true, std::memory_order_relaxed);
        }
      }
      break;
    }
    case Type::kWheel: {
      f32 remainder = state.wheel_remainder.load(std::memory_order_relaxed);
      f32 whole = 0.0f;
      f32 next = 0.0f;
      do {
        const f32 total = remainder + event.scroll_y;
        whole = std::trunc(total);
        next = total - whole;
      } while (
          !state.wheel_remainder.compare_exchange_weak(remainder, next, std::memory_order_relaxed));
      state.wheel_accum.fetch_add(static_cast<i32>(whole), std::memory_order_relaxed);
      break;
    }
    case Type::kFocusGained:
      state.focused.store(true, std::memory_order_relaxed);
      break;
    case Type::kFocusLost:
      state.focused.store(false, std::memory_order_relaxed);
      for (auto& word : state.keys) {
        word.store(0, std::memory_order_relaxed);
      }
      state.buttons.store(0, std::memory_order_relaxed);
      state.motion_dx.store(0.0f, std::memory_order_relaxed);
      state.motion_dy.store(0.0f, std::memory_order_relaxed);
      state.wheel_accum.store(0, std::memory_order_relaxed);
      state.wheel_remainder.store(0.0f, std::memory_order_relaxed);
      state.wheel_taken.store(0, std::memory_order_relaxed);
      state.moved.store(false, std::memory_order_relaxed);
      state.has_position.store(false, std::memory_order_relaxed);
      break;
    case Type::kResize:
      state.width.store(event.width, std::memory_order_relaxed);
      state.height.store(event.height, std::memory_order_relaxed);
      break;
    case Type::kKeyChar:
      break;
  }
  state.keyboard_mouse->OnEvent(forwarded);
}

void InputSystem::SetInputCaptured(bool captured) {
  state_->captured.store(captured, std::memory_order_relaxed);
}

bool InputSystem::IsKeyDown(VirtualKey key) const {
  const auto index = static_cast<u16>(key);
  if (index >= 256) {
    return false;
  }
  return (state_->keys[index >> 6].load(std::memory_order_relaxed) >> (index & 63)) & 1;
}

bool InputSystem::IsAnyKeyDown() const {
  return std::ranges::any_of(
      state_->keys, [](const auto& word) { return word.load(std::memory_order_relaxed) != 0; });
}

KeyModifiers InputSystem::GetModifiers() const {
  KeyModifiers mods = KeyModifiers::kNone;
  if (IsKeyDown(VirtualKey::kShift)) {
    mods |= KeyModifiers::kShift;
  }
  if (IsKeyDown(VirtualKey::kControl)) {
    mods |= KeyModifiers::kCtrl;
  }
  if (IsKeyDown(VirtualKey::kMenu)) {
    mods |= KeyModifiers::kAlt;
  }
  return mods;
}

PointerState InputSystem::GetPointer() const {
  const State& state = *state_;
  return {.x = state.x.load(std::memory_order_relaxed),
          .y = state.y.load(std::memory_order_relaxed),
          .window_width = state.width.load(std::memory_order_relaxed),
          .window_height = state.height.load(std::memory_order_relaxed),
          .has_position = state.has_position.load(std::memory_order_relaxed)};
}

bool InputSystem::IsButtonDown(MouseButton button) const {
  return (state_->buttons.load(std::memory_order_relaxed) & ButtonBit(button)) != 0;
}

bool InputSystem::IsAnyButtonDown() const {
  return state_->buttons.load(std::memory_order_relaxed) != 0;
}

bool InputSystem::TakePointerMoved() {
  return state_->moved.exchange(false, std::memory_order_relaxed);
}

PointerDelta InputSystem::TakeMotion() {
  return {.dx = state_->motion_dx.exchange(0.0f, std::memory_order_relaxed),
          .dy = state_->motion_dy.exchange(0.0f, std::memory_order_relaxed)};
}

PointerDelta InputSystem::PeekMotion() const {
  return {.dx = state_->motion_dx.load(std::memory_order_relaxed),
          .dy = state_->motion_dy.load(std::memory_order_relaxed)};
}

i32 InputSystem::TakeWheel() {
  const i32 detents = state_->wheel_accum.exchange(0, std::memory_order_relaxed);
  state_->wheel_taken.store(detents, std::memory_order_relaxed);
  return detents;
}

i32 InputSystem::GetWheel() const {
  return state_->wheel_taken.load(std::memory_order_relaxed);
}

void InputSystem::SetPointerMode(PointerMode mode) {
  state_->requested_mode.store(mode, std::memory_order_relaxed);
  std::lock_guard lock(state_->pointer_mutex);
  if (state_->pointer_listener) {
    state_->pointer_listener();
  }
}

PointerMode InputSystem::GetPointerModeToApply() const {
  const State& state = *state_;
  if (!state.IsActive()) {
    return PointerMode::kFree;
  }
  if (state.keyboard_mouse->IsPointerLockWanted()) {
    return PointerMode::kLocked;
  }
  return state.requested_mode.load(std::memory_order_relaxed);
}

ScopeGuard InputSystem::SetPointerModeListener(MoveOnlyFunction<void()> listener) {
  State* state = state_.get();
  u64 serial = 0;
  {
    std::lock_guard lock(state->pointer_mutex);
    state->pointer_listener = std::move(listener);
    serial = ++state->pointer_serial;
  }
  return ScopeGuard([state, serial] {
    std::lock_guard lock(state->pointer_mutex);
    if (state->pointer_serial == serial) {
      state->pointer_listener = {};
    }
  });
}

}  // namespace rex::hid
