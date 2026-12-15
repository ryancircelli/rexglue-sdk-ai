#include "xam/xam_state.h"

#include <algorithm>
#include <atomic>
#include <format>

#include <rex/assert.h>
#include <rex/module.h>
#include <rex/logging/log_category.h>
#include <rex/launch_request.h>
#include <rex/xam/launch_data.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include <rex/ui/ui_system.h>

#include "xam/app/xam_apps.h"
#include "xam/xam_module.h"

namespace rex::xam {

namespace {

constexpr u32 kXNotificationSystemSignInChanged = 0x0000000A;
constexpr u32 kXNotificationSystemInputDevicesChanged = 0x00000012;

std::atomic<XAMState*> g_current{nullptr};

template <typename T>
T& Require() {
  T* found = REX_INTERFACE(T);
  REX_ASSERT(found != nullptr);
  return *found;
}

}  // namespace

XAMState* FindCurrentXAM() {
  return g_current.load(std::memory_order_acquire);
}

XAMState& CurrentXAM() {
  XAMState* state = FindCurrentXAM();
  REX_ASSERT(state != nullptr);
  return *state;
}

const XAMTitle& CurrentTitle() {
  return CurrentXAM().GetTitle();
}

XAMTitle::XAMTitle(const XAMKernelInterfaces& title)
    : XAMKernelInterfaces(title),
      objects(Require<kernel::IObjectTable>()),
      threads(Require<kernel::IThreadRegistry>()),
      modules(Require<kernel::IModuleRegistry>()),
      notifier(Require<kernel::INotificationBroadcaster>()),
      overlapped_dispatcher(Require<kernel::IOverlappedDispatcher>()) {}

namespace {
struct InitialLaunchData {
  bool set = false;
  std::vector<u8> data;
  u32 flags = 0;
  std::string path;
};
InitialLaunchData g_initial_launch;
}  // namespace

void SetInitialLaunchData(std::vector<u8> data, u32 flags, std::string path) {
  g_initial_launch = {true, std::move(data), flags, std::move(path)};
  // The XAM state may already exist (the host hook can run after title setup): apply to it too.
  if (XAMState* live = FindCurrentXAM()) {
    auto& ls = live->GetLoaderState();
    ls.launch_data_present = !g_initial_launch.data.empty();
    ls.launch_data = g_initial_launch.data;
    ls.launch_flags = g_initial_launch.flags;
    if (!g_initial_launch.path.empty()) ls.launch_path = g_initial_launch.path;
  }
}

void ResetInitialLaunchData() {
  g_initial_launch = {};
}

XAMState::XAMState(const XAMKernelInterfaces& title) : title_(title) {
  // Started by a hand-over from another executable of the package: its launch path, flags and data.
  if (!g_initial_launch.set) {
    if (auto incoming = rex::TakeIncomingLaunch()) {
      g_initial_launch = {true, std::move(incoming->data), incoming->flags, std::move(incoming->path)};
    }
  }
  if (g_initial_launch.set) {
    loader_state_.launch_data_present = !g_initial_launch.data.empty();
    loader_state_.launch_data = g_initial_launch.data;
    loader_state_.launch_flags = g_initial_launch.flags;
    if (!g_initial_launch.path.empty()) loader_state_.launch_path = g_initial_launch.path;
  }
  app_manager_ = std::make_unique<rex::xam::AppManager>();
  const auto& settings = GetXAMSettings();
  const u32 signed_in_count =
      settings.local_profile_count ? std::clamp<u32>(settings.local_profile_count->Get(), 1, 4) : 1;
  for (u32 i = 0; i < user_profiles_.size(); ++i) {
    const auto* slot_name = i > 0 ? settings.local_profile_names[i - 1] : nullptr;
    const std::string name = rex::xam::UserProfile::PlayerName(
        i, settings.gamertag ? settings.gamertag->Get() : std::string(),
        slot_name ? slot_name->Get() : std::string());
    user_profiles_[i] = std::make_unique<rex::xam::UserProfile>(i, name, i < signed_in_count);
  }
  content_manager_ = std::make_unique<ContentManager>(title_, *user_profiles_[0]);
  for (auto& profile : user_profiles_) {
    profile->SetContentManager(*content_manager_,
                               [this] { return content_manager_->GetTitleID(); });
  }
  achievement_manager_ = std::make_unique<AchievementManager>();
  app_manager_->RegisterApp(std::make_unique<apps::XMPApp>(title_));
  app_manager_->RegisterApp(std::make_unique<apps::XGIApp>(title_, *achievement_manager_));
  app_manager_->RegisterApp(std::make_unique<apps::XLiveBaseApp>(title_));
  app_manager_->RegisterApp(std::make_unique<apps::XAMApp>(title_, *content_manager_));
  g_current.store(this, std::memory_order_release);
}

XAMState::~XAMState() {
  XAMState* self = this;
  g_current.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  std::lock_guard lock(heap_mutex_);
  for (const auto& block : heap_blocks_) {
    title_.heap.SystemHeapFree(block.first);
  }
  heap_blocks_.clear();
}

u32 XAMState::GetSignedInUserMask() const {
  u32 mask = 0;
  for (u32 i = 0; i < user_profiles_.size(); ++i) {
    if (user_profiles_[i]->GetSigninState()) {
      mask |= 1u << i;
    }
  }
  return mask;
}

u32 XAMState::GetTitleID() const {
  return content_manager_->GetTitleID();
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> XAMState::OpenTitleXDBF() const {
  return content_manager_->GetTitleXDBF();
}

void XAMState::ReleaseApps() {
  app_manager_.reset();
}

u32 XAMState::AllocHeap(u32 size) {
  const u32 address = title_.heap.SystemHeapAlloc(size);
  if (address) {
    std::lock_guard lock(heap_mutex_);
    heap_blocks_.insert_or_assign(address, size);
  }
  return address;
}

bool XAMState::FreeHeap(u32 address) {
  {
    std::lock_guard lock(heap_mutex_);
    if (heap_blocks_.erase(address) == 0) {
      return false;
    }
  }
  title_.heap.SystemHeapFree(address);
  return true;
}

bool XAMState::UpsertQosListen(u64 key_id, bool set_enabled, bool enabled, bool set_data,
                               std::span<const u8> data, bool set_bps, u32 bits_per_sec) {
  constexpr size_t kMaxQosListeners = 64;
  std::lock_guard lock(qos_mutex_);
  auto it = qos_listeners_.find(key_id);
  if (it == qos_listeners_.end()) {
    if (qos_listeners_.size() >= kMaxQosListeners) {
      return false;
    }
    it = qos_listeners_.emplace(key_id, QosListenEntry{}).first;
  }
  if (set_enabled) {
    it->second.enabled = enabled;
  }
  if (set_data) {
    it->second.data.assign(data.begin(), data.end());
  }
  if (set_bps) {
    it->second.bits_per_sec = bits_per_sec;
  }
  return true;
}

void XAMState::RemoveQosListen(u64 key_id) {
  std::lock_guard lock(qos_mutex_);
  qos_listeners_.erase(key_id);
}

std::optional<QosListenEntry> XAMState::FindQosListen(u64 key_id) const {
  std::lock_guard lock(qos_mutex_);
  auto it = qos_listeners_.find(key_id);
  if (it == qos_listeners_.end()) {
    return std::nullopt;
  }
  return it->second;
}

void XAMState::AttachInput(rex::hid::IInputSystem* input) {
  kernel::INotificationBroadcaster& notifier = title_.notifier;
  connected_pad_mask_.store(0, std::memory_order_release);
  input_ = input;
  if (input_) {
    pad_watch_ = input_->OnConnectionChange([this, &notifier](u32 user, bool connected) {
      if (user < rex::hid::IInputSystem::kMaxUsers) {
        if (connected) {
          connected_pad_mask_.fetch_or(1u << user, std::memory_order_release);
        } else {
          connected_pad_mask_.fetch_and(~(1u << user), std::memory_order_release);
        }
      }
      if (connected) {
        OnPadConnected(user);
      }
      notifier.BroadcastNotification(kXNotificationSystemInputDevicesChanged, 0);
    });
    // Pads already connected raise no event.
    for (u32 user = 1; user < rex::hid::IInputSystem::kMaxUsers; ++user) {
      if (input_->GetCapabilities(user)) {
        connected_pad_mask_.fetch_or(1u << user, std::memory_order_release);
      }
      if (input_->GetPadInfo(user)) {
        OnPadConnected(user);
      }
    }
  } else {
    REXHID_INFO("no input system is attached, the title sees no pads");
  }
}

void XAMState::OnPadConnected(u32 user_index) {
  rex::xam::UserProfile* profile = GetUserProfile(user_index);
  if (profile && profile->SignIn()) {
    REXXAM_INFO("pad {} connected: local profile signed in", user_index + 1);
    title_.notifier.BroadcastNotification(kXNotificationSystemSignInChanged, GetSignedInUserMask());
  }
}

void XAMState::DetachInput() {
  pad_watch_ = {};
  input_ = nullptr;
  connected_pad_mask_.store(0, std::memory_order_release);
}

void XAMState::SetUI(rex::ui::IUISystem* ui) {
  ui_watch_ = {};
  SetGuideOpen(false);
  ui_ = ui;
  if (ui_) {
    ui_watch_ = ui_->AddEventListener(guide_watch_);
  }
}

void XAMState::SetGuideOpen(bool open) {
  if (guide_open_.exchange(open) == open) {
    return;
  }
  if (open) {
    IncrementShownPrompts();
  } else {
    DecrementShownPrompts();
  }
  // XN_SYS_UI (0x9): the notification the XAM dialogs send, so games pause where the 360 would.
  title_.notifier.BroadcastNotification(0x9, open ? 1 : 0);
  REXXAM_INFO("[guide] XN_SYS_UI {} sent (system UI {})", open, open ? "open" : "closed");
}

void XAMState::GuideWatch::OnUIEvent(const rex::ui::UIEvent& event) {
  if (const auto* overlay = event.As<rex::ui::OverlayEvent>(); overlay && overlay->GetName() == "guide") {
    state.SetGuideOpen(overlay->IsVisible());
  }
}

}  // namespace rex::xam
