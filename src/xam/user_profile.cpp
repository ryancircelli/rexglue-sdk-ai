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

#include <sstream>

#include <format>

#include <rex/instance_env.h>
#include <rex/logging/log_category.h>
#include <rex/platform/process.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/user_profile.h>

namespace rex::xam {

UserProfile::UserProfile() : UserProfile(0, "User", true) {}

void UserProfile::SetName(std::string_view name) {
  std::string clean = SanitizeName(name);
  std::lock_guard lock(name_mutex_);
  name_ = std::move(clean);
}

std::string UserProfile::SanitizeName(std::string_view name) {
  std::string sanitized;
  for (char c : name) {
    if (sanitized.size() == 15) {
      break;
    }
    if (c >= 0x20 && c <= 0x7E) {
      sanitized.push_back(c);
    }
  }
  return sanitized;
}

namespace {

std::string CleanName(std::string_view name) {
  constexpr std::string_view kSpace = " \t\r\n";
  const size_t first = name.find_first_not_of(kSpace);
  if (first == std::string_view::npos) {
    return {};
  }
  std::string clean = UserProfile::SanitizeName(name.substr(first));
  const size_t last = clean.find_last_not_of(' ');
  clean.resize(last == std::string::npos ? 0 : last + 1);
  return clean;
}

}  // namespace

std::string UserProfile::PlayerName(u32 user_index, std::string_view gamertag,
                                    std::string_view slot_name) {
  std::string tag = CleanName(gamertag);
  if (tag.empty()) {
    if (auto env = rex::platform::GetEnvironmentValue("REX_USER_GAMERTAG")) {
      tag = CleanName(*env);
    }
  }
  if (user_index == 0) {
    return tag.empty() ? "User" : tag;
  }
  const std::string player = std::format("Player {}", user_index + 1);
  std::string slot = CleanName(slot_name);
  if (!slot.empty() && slot != player) {
    return slot;
  }
  if (tag.empty()) {
    return player;
  }
  // " (N)" takes 4 of the 15 characters.
  return CleanName(std::format("{} ({})", CleanName(tag.substr(0, 11)), user_index + 1));
}

UserProfile::UserProfile(u32 user_index, std::string_view name, bool signed_in)
    : user_index_(user_index), signed_in_(signed_in) {
  // A title rejects any XUID with bits 54 or 55 set (mask 0x00C0000000000000).
  // Copies of the game on one machine (REX_INSTANCE) each get their own players: a System Link host drops a joiner
  // whose XUID it already has. Copy n adds n to the second byte (0xBA + 15 cannot carry); copy 0 keeps the old XUIDs.
  const int copy = rex::InstanceIndex();
  xuid_ = 0xB13EBABEBABEBABE + user_index + (copy > 0 ? u64(copy) << 8 : 0);
  name_ = SanitizeName(name);

  // XPROFILE_GAMER_YAXIS_INVERSION
  AddSetting(std::make_unique<Int32Setting>(0x10040002, 0));
  // XPROFILE_OPTION_CONTROLLER_VIBRATION
  AddSetting(std::make_unique<Int32Setting>(0x10040003, 3));
  // XPROFILE_GAMERCARD_ZONE
  AddSetting(std::make_unique<Int32Setting>(0x10040004, 0));
  // XPROFILE_GAMERCARD_REGION
  AddSetting(std::make_unique<Int32Setting>(0x10040005, 0));
  // XPROFILE_GAMERCARD_CRED
  AddSetting(std::make_unique<Int32Setting>(0x10040006, 0xFA));
  // XPROFILE_GAMERCARD_REP
  AddSetting(std::make_unique<FloatSetting>(0x5004000B, 0.0f));
  // XPROFILE_OPTION_VOICE_MUTED
  AddSetting(std::make_unique<Int32Setting>(0x1004000C, 0));
  // XPROFILE_OPTION_VOICE_THRU_SPEAKERS
  AddSetting(std::make_unique<Int32Setting>(0x1004000D, 0));
  // XPROFILE_OPTION_VOICE_VOLUME
  AddSetting(std::make_unique<Int32Setting>(0x1004000E, 0x64));
  // XPROFILE_GAMERCARD_MOTTO
  AddSetting(std::make_unique<UnicodeSetting>(0x402C0011, u""));
  // XPROFILE_GAMERCARD_TITLES_PLAYED
  AddSetting(std::make_unique<Int32Setting>(0x10040012, 1));
  // XPROFILE_GAMERCARD_ACHIEVEMENTS_EARNED
  AddSetting(std::make_unique<Int32Setting>(0x10040013, 0));
  // XPROFILE_GAMER_DIFFICULTY
  AddSetting(std::make_unique<Int32Setting>(0x10040015, 0));
  // XPROFILE_GAMER_CONTROL_SENSITIVITY
  AddSetting(std::make_unique<Int32Setting>(0x10040018, 0));
  // Preferred color 1
  AddSetting(std::make_unique<Int32Setting>(0x1004001D, 0xFFFF0000u));
  // Preferred color 2
  AddSetting(std::make_unique<Int32Setting>(0x1004001E, 0xFF00FF00u));
  // XPROFILE_GAMER_ACTION_AUTO_AIM
  AddSetting(std::make_unique<Int32Setting>(0x10040022, 1));
  // XPROFILE_GAMER_ACTION_AUTO_CENTER
  AddSetting(std::make_unique<Int32Setting>(0x10040023, 0));
  // XPROFILE_GAMER_ACTION_MOVEMENT_CONTROL
  AddSetting(std::make_unique<Int32Setting>(0x10040024, 0));
  // XPROFILE_GAMER_RACE_TRANSMISSION
  AddSetting(std::make_unique<Int32Setting>(0x10040026, 0));
  // XPROFILE_GAMER_RACE_CAMERA_LOCATION
  AddSetting(std::make_unique<Int32Setting>(0x10040027, 0));
  // XPROFILE_GAMER_RACE_BRAKE_CONTROL
  AddSetting(std::make_unique<Int32Setting>(0x10040028, 0));
  // XPROFILE_GAMER_RACE_ACCELERATOR_CONTROL
  AddSetting(std::make_unique<Int32Setting>(0x10040029, 0));
  // XPROFILE_GAMERCARD_TITLE_CRED_EARNED
  AddSetting(std::make_unique<Int32Setting>(0x10040038, 0));
  // XPROFILE_GAMERCARD_TITLE_ACHIEVEMENTS_EARNED
  AddSetting(std::make_unique<Int32Setting>(0x10040039, 0));

  // XPROFILE_GAMERCARD_PICTURE_KEY
  AddSetting(std::make_unique<UnicodeSetting>(0x4064000F, u"gamercard_picture_key"));

  // XPROFILE_TITLE_SPECIFIC1
  AddSetting(std::make_unique<BinarySetting>(0x63E83FFF));
  // XPROFILE_TITLE_SPECIFIC2
  AddSetting(std::make_unique<BinarySetting>(0x63E83FFE));
  // XPROFILE_TITLE_SPECIFIC3
  AddSetting(std::make_unique<BinarySetting>(0x63E83FFD));
}

void UserProfile::AddSetting(std::unique_ptr<Setting> setting) {
  Setting* previous_setting = setting.get();
  std::swap(settings_[setting->setting_id], previous_setting);

  if (setting->is_set && setting->IsTitleSpecific()) {
    SaveSetting(setting.get());
  }

  if (previous_setting) {
    for (auto vec_it = setting_list_.begin(); vec_it != setting_list_.end(); ++vec_it) {
      if (vec_it->get() == previous_setting) {
        vec_it->swap(setting);
        break;
      }
    }
  } else {
    setting_list_.push_back(std::move(setting));
  }
}

UserProfile::Setting* UserProfile::GetSetting(u32 setting_id) {
  const auto& it = settings_.find(setting_id);
  if (it == settings_.end()) {
    return nullptr;
  }
  UserProfile::Setting* setting = it->second;
  if (setting->IsTitleSpecific()) {
    if (title_id_() != setting->loaded_title_id) {
      LoadSetting(setting);
    }
  }
  return setting;
}

void UserProfile::LoadSetting(UserProfile::Setting* setting) {
  if (setting->IsTitleSpecific()) {
    auto content_dir = content_->ResolveGameUserContentPath(GetName());
    auto setting_id = std::format("{:08X}", setting->setting_id);
    auto file_path = content_dir / setting_id;
    if (auto serialized_data = rex::platform::ReadHostFile(file_path)) {
      setting->Deserialize(*serialized_data);
      setting->loaded_title_id = title_id_();
      REXSYS_INFO("[save] profile setting {} of {} ({} bytes) read from {}", setting_id, GetName(),
                  serialized_data->size(), rex::string::PathToUTF8(file_path));
    }
  } else {
    REXSYS_WARN("Attempting to load unsupported profile setting from disk");
  }
}

void UserProfile::SaveSetting(UserProfile::Setting* setting) {
  if (setting->IsTitleSpecific()) {
    auto serialized_setting = setting->Serialize();
    auto content_dir = content_->ResolveGameUserContentPath(GetName());
    std::filesystem::create_directories(content_dir);
    auto setting_id = std::format("{:08X}", setting->setting_id);
    auto file_path = content_dir / setting_id;
    if (auto written = rex::platform::WriteHostFile(file_path, serialized_setting); !written) {
      REXSYS_WARN("profile setting is not saved, {}", written.error().message);
    } else {
      REXSYS_INFO("[save] profile setting {} of {} ({} bytes) written to {}", setting_id, GetName(),
                  serialized_setting.size(), rex::string::PathToUTF8(file_path));
    }
  } else {
    REXSYS_WARN("Attempting to save unsupported profile setting to disk");
  }
}

}  // namespace rex::xam
