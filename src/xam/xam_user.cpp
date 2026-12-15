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

#include "xam/xam_state.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>

#include "xam/xam_ui.h"
#include <rex/logging/log_category.h>
#include "xam/categories.h"
#include <rex/math.h>
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/xam/achievement_manager.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/user_profile.h>
#include <rex/kernel/thread_registry.h>
#include <rex/types.h>
#include <rex/string/text.h>
#include <rex/kernel/title_runtime.h>
#include <rex/setting.h>
#include "xam/enumerator_object.h"
#include "xam/live_broker.h"
#include <rex/kernel/object/xam_object.h>
#include <rex/kernel/object/object_block.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/types/io.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/types/status.h>
#include "xam/stub_log.h"
#include <rex/kernel/types/content.h>
#include "xam/xam_bodies.h"
#include "xam/xam_module.h"

namespace rex {
namespace xam {

using namespace rex::kernel;

// Whether `xuid` names local player `user_index`, whose offline XUID is `offline_xuid`. With a Live
// broker configured, player 1 is also known by its online XUID.
REX_XAM_API bool XuidNamesLocalPlayer(const live::Config& config, u32 user_index, u64 offline_xuid,
                                      u64 xuid) {
  if (!xuid) {
    return false;
  }
  if (xuid == offline_xuid) {
    return true;
  }
  return user_index == 0 && config.enabled() && xuid == live::OnlineXuid(offline_xuid);
}

// The name a title sees for local player `user_index`: the Live gamertag for player 1 when online.
static std::string LocalPlayerName(u32 user_index, const std::string& profile_name) {
  const auto& config = live::ActiveConfig();
  if (user_index == 0 && config.enabled() && !config.gamertag.empty()) {
    return config.gamertag;
  }
  return profile_name;
}

i32 XamUserGetXUID_entry(u32 user_index, u32 type_mask, MappedU64 xuid_ptr) {
  REX_ASSERT(type_mask == 1 || type_mask == 2 || type_mask == 3 || type_mask == 4 ||
             type_mask == 7);
  if (!xuid_ptr) {
    return static_cast<i32>(kernel::X_E_INVALIDARG);
  }
  u32 result = kernel::X_E_NO_SUCH_USER;
  u64 xuid = 0;
  if (user_index < 4) {
    if (auto* user_profile = CurrentXAM().SignedInProfile(user_index)) {
      auto type = user_profile->GetType() & type_mask;
      if (type & (1 | 2 | 4)) {
        xuid = user_profile->GetXUID();
        // Signed in to Live: player 1's online XUID, when the title accepts one.
        if (user_index == 0 && (type_mask & 2) && live::ActiveConfig().enabled()) {
          xuid = live::OnlineXuid(xuid);
        }
        result = kernel::X_E_SUCCESS;
      }
    }
  } else {
    result = kernel::X_E_INVALIDARG;
  }
  *xuid_ptr = xuid;
  return static_cast<i32>(result);
}

u32 XamUserGetSigninState_entry(u32 user_index) {
  u32 signin_state = 0;
  if (auto* user_profile = CurrentXAM().GetUserProfile(user_index)) {
    signin_state =
        live::SigninState(live::ActiveConfig(), user_index, user_profile->GetSigninState());
  }
  return signin_state;
}

struct X_USER_SIGNIN_INFO {
  be_u64 xuid;
  be_u32 unk08;
  be_u32 signin_state;
  be_u32 unk10;
  be_u32 unk14;
  char name[16];
};
REX_STATIC_ASSERT_SIZE(X_USER_SIGNIN_INFO, 40);

i32 XamUserGetSigninInfo_entry(u32 user_index, [[maybe_unused]] u32 flags,
                               GuestPtrT<X_USER_SIGNIN_INFO> info) {
  if (!info) {
    return static_cast<i32>(kernel::X_E_INVALIDARG);
  }

  std::memset(info, 0, sizeof(X_USER_SIGNIN_INFO));
  auto* user_profile = CurrentXAM().SignedInProfile(user_index);
  if (!user_profile) {
    return static_cast<i32>(kernel::X_E_NO_SUCH_USER);
  }

  info->xuid = user_profile->GetXUID();
  info->signin_state = live::SigninState(live::ActiveConfig(), user_index,
                                         user_profile->GetSigninState());
  if (info->signin_state == live::kSignedInToLive) {
    info->xuid = live::OnlineXuid(user_profile->GetXUID());
  }
  rex::string::CopyTruncating(info->name, LocalPlayerName(user_index, user_profile->GetName()),
                              rex::CountOf(info->name));
  return kernel::X_E_SUCCESS;
}

u32 XamUserGetName_entry(u32 user_index, MappedString buffer, u32 buffer_len) {
  if (user_index >= 4) {
    return kernel::X_E_INVALIDARG;
  }

  auto* user_profile = CurrentXAM().SignedInProfile(user_index);
  if (!user_profile) {
    return kernel::X_E_NO_SUCH_USER;
  }

  const std::string user_name = LocalPlayerName(user_index, user_profile->GetName());
  rex::string::CopyTruncating(buffer, user_name, std::min(buffer_len, static_cast<u32>(16)));
  return kernel::X_E_SUCCESS;
}

u32 XamUserGetGamerTag_entry(u32 user_index, MappedWString buffer, u32 buffer_len) {
  if (user_index >= 4) {
    return kernel::X_E_INVALIDARG;
  }

  auto* user_profile = CurrentXAM().SignedInProfile(user_index);
  if (!user_profile) {
    return kernel::X_E_NO_SUCH_USER;
  }

  if (!buffer || buffer_len < 16) {
    return kernel::X_E_INVALIDARG;
  }

  auto user_name = rex::string::ToUTF16(LocalPlayerName(user_index, user_profile->GetName()));
  rex::string::CopyAndSwapTruncating(buffer, user_name, std::min(buffer_len, static_cast<u32>(16)));
  return kernel::X_E_SUCCESS;
}

struct X_USER_READ_PROFILE_SETTINGS {
  be_u32 setting_count;
  be_u32 settings_ptr;
};
REX_STATIC_ASSERT_SIZE(X_USER_READ_PROFILE_SETTINGS, 8);

/** Finds the controller slot of the signed-in local profile with a XUID. */
static bool FindUserIndexForXuid(u64 xuid, u32* index_out) {
  if (!xuid) {
    return false;
  }
  for (u32 i = 0; i < 4; ++i) {
    auto* profile = CurrentXAM().SignedInProfile(i);
    if (profile && XuidNamesLocalPlayer(live::ActiveConfig(), i, profile->GetXUID(), xuid)) {
      *index_out = i;
      return true;
    }
  }
  return false;
}

u32 XamUserReadProfileSettingsEx([[maybe_unused]] u32 title_id, u32 user_index, u32 xuid_count,
                                 be_u64* xuids, u32 setting_count, be_u32* setting_ids,
                                 [[maybe_unused]] u32 unk, be_u32* buffer_size_ptr, u8* buffer,
                                 kernel::XOVERLAPPED* overlapped) {
  const bool by_xuid = xuid_count && xuids;
  const u32 xuid_entries = by_xuid ? xuid_count : 1;

  if (setting_count < 1 || setting_count > 32) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  if (!buffer_size_ptr) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  auto buffer_size = static_cast<u32>(*buffer_size_ptr);
  if (buffer_size && !buffer) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  u32 needed_header_size = 0;
  u32 needed_data_size = 0;
  for (u32 i = 0; i < setting_count; ++i) {
    needed_header_size += sizeof(rex::xam::X_USER_PROFILE_SETTING);
    rex::xam::UserProfile::Setting::Key setting_key;
    setting_key.value = static_cast<u32>(setting_ids[i]);
    switch (static_cast<rex::xam::UserProfile::Setting::Type>(setting_key.type)) {
      case rex::xam::UserProfile::Setting::Type::kUnicode:
      case rex::xam::UserProfile::Setting::Type::kBinary:
        needed_data_size += setting_key.size;
        break;
      default:
        break;
    }
  }
  needed_header_size *= xuid_entries;
  needed_data_size *= xuid_entries;
  needed_header_size += sizeof(X_USER_READ_PROFILE_SETTINGS);

  u32 needed_size = needed_header_size + needed_data_size;
  if (!buffer || buffer_size < needed_size) {
    if (!buffer_size) {
      *buffer_size_ptr = needed_size;
    }
    return kernel::X_ERROR_INSUFFICIENT_BUFFER;
  }

  auto* indexed_profile = by_xuid ? nullptr : CurrentXAM().SignedInProfile(user_index);
  if (!by_xuid && !indexed_profile) {
    if (overlapped) {
      CurrentTitle().overlapped_dispatcher.Complete(
          CurrentTitle().membase.HostToGuestVirtual(overlapped),
          {.result = kernel::X_ERROR_NO_SUCH_USER});
      return kernel::X_ERROR_IO_PENDING;
    }
    return kernel::X_ERROR_NO_SUCH_USER;
  }

  auto out_header = reinterpret_cast<X_USER_READ_PROFILE_SETTINGS*>(buffer);
  auto out_setting = reinterpret_cast<rex::xam::X_USER_PROFILE_SETTING*>(&out_header[1]);
  out_header->setting_count = xuid_entries * setting_count;
  out_header->settings_ptr = CurrentTitle().membase.HostToGuestVirtual(out_setting);

  rex::xam::UserProfile::SettingByteStream out_stream(
      CurrentTitle().membase.HostToGuestVirtual(buffer), buffer, buffer_size, needed_header_size);
  for (u32 x = 0; x < xuid_entries; ++x) {
    const u64 xuid = by_xuid ? static_cast<u64>(xuids[x]) : 0;
    // A XUID reads the signed-in local profile that owns it; any other XUID reads no values.
    rex::xam::UserProfile* profile = indexed_profile;
    u32 xuid_index = 0;
    if (by_xuid && FindUserIndexForXuid(xuid, &xuid_index)) {
      profile = CurrentXAM().SignedInProfile(xuid_index);
    }
    for (u32 n = 0; n < setting_count; ++n) {
      u32 setting_id = setting_ids[n];
      rex::xam::UserProfile::Setting* setting = profile ? profile->GetSetting(setting_id) : nullptr;
      if (profile && !setting) {
        REX_XAM_STUB("XamUserReadProfileSettingsEx setting {:08X}", setting_id);
      }

      std::memset(out_setting, 0, sizeof(rex::xam::X_USER_PROFILE_SETTING));
      out_setting->from = !setting || !setting->is_set ? 0 : setting->IsTitleSpecific() ? 2 : 1;
      if (by_xuid) {
        out_setting->xuid = xuid;
      } else {
        out_setting->user_index = user_index;
      }
      out_setting->setting_id = setting_id;

      if (setting && setting->is_set) {
        setting->WriteTo(&out_setting->data, &out_stream);
      }
      ++out_setting;
    }
  }

  if (overlapped) {
    CurrentTitle().overlapped_dispatcher.Complete(
        CurrentTitle().membase.HostToGuestVirtual(overlapped), {.result = kernel::X_ERROR_SUCCESS});
    return kernel::X_ERROR_IO_PENDING;
  }
  return kernel::X_ERROR_SUCCESS;
}

u32 XamUserReadProfileSettings_entry(u32 title_id, u32 user_index, u32 xuid_count, MappedU64 xuids,
                                     u32 setting_count, MappedU32 setting_ids,
                                     MappedU32 buffer_size_ptr, MappedVoid buffer_ptr,
                                     GuestPtrT<kernel::XOVERLAPPED> overlapped) {
  return XamUserReadProfileSettingsEx(title_id, user_index, xuid_count, xuids, setting_count,
                                      setting_ids, 0, buffer_size_ptr, buffer_ptr, overlapped);
}

u32 XamUserReadProfileSettingsEx_entry(u32 title_id, u32 user_index, u32 xuid_count,
                                       MappedU64 xuids, u32 setting_count, MappedU32 setting_ids,
                                       MappedU32 buffer_size_ptr, u32 unk_2, MappedVoid buffer_ptr,
                                       GuestPtrT<kernel::XOVERLAPPED> overlapped) {
  return XamUserReadProfileSettingsEx(title_id, user_index, xuid_count, xuids, setting_count,
                                      setting_ids, unk_2, buffer_size_ptr, buffer_ptr, overlapped);
}

u32 XamUserWriteProfileSettings_entry([[maybe_unused]] u32 title_id, u32 user_index,
                                      u32 setting_count,
                                      GuestPtrT<rex::xam::X_USER_PROFILE_SETTING> settings,
                                      GuestPtrT<kernel::XOVERLAPPED> overlapped) {
  if (!setting_count || !settings) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  auto* write_profile = CurrentXAM().SignedInProfile(user_index);
  if (!write_profile) {
    if (overlapped) {
      CurrentTitle().overlapped_dispatcher.Complete(overlapped.GetGuestAddress(),
                                                    {.result = kernel::X_ERROR_NO_SUCH_USER});
      return kernel::X_ERROR_IO_PENDING;
    }
    return kernel::X_ERROR_NO_SUCH_USER;
  }
  auto& user_profile = *write_profile;

  REXXAM_INFO("XamUserWriteProfileSettings: user {} ({}), {} setting(s), first {:08X}", user_index,
              user_profile.GetName(), setting_count, static_cast<u32>(settings[0].setting_id));

  for (u32 n = 0; n < setting_count; ++n) {
    const rex::xam::X_USER_PROFILE_SETTING& setting = settings[n];

    auto setting_type = static_cast<rex::xam::UserProfile::Setting::Type>(setting.data.type);
    if (setting_type == rex::xam::UserProfile::Setting::Type::kUnset) {
      continue;
    }

    REXXAM_DEBUG(
        "XamUserWriteProfileSettings: setting index [{}]:"
        " from={} setting_id={:08X} data.type={}",
        n, static_cast<u32>(setting.from), static_cast<u32>(setting.setting_id), setting.data.type);

    switch (setting_type) {
      case rex::xam::UserProfile::Setting::Type::kContext:
      case rex::xam::UserProfile::Setting::Type::kBinary: {
        u8* binary_ptr = CurrentTitle().membase.TranslateVirtual(setting.data.binary.ptr);
        size_t binary_size = setting.data.binary.size;
        std::vector<u8> bytes(binary_size, 0);
        if (setting.data.binary.ptr && binary_size) {
          std::memcpy(bytes.data(), binary_ptr, binary_size);
        }
        user_profile.AddSetting(
            std::make_unique<rex::xam::UserProfile::BinarySetting>(setting.setting_id, bytes));
      } break;
      case rex::xam::UserProfile::Setting::Type::kUnicode:
      case rex::xam::UserProfile::Setting::Type::kDouble:
      case rex::xam::UserProfile::Setting::Type::kFloat:
      case rex::xam::UserProfile::Setting::Type::kInt32:
      case rex::xam::UserProfile::Setting::Type::kInt64:
      case rex::xam::UserProfile::Setting::Type::kDateTime:
      default: {
        REX_XAM_STUB("XamUserWriteProfileSettings data type {}", setting_type);
      } break;
    };
  }

  if (overlapped) {
    CurrentTitle().overlapped_dispatcher.Complete(overlapped.GetGuestAddress(),
                                                  {.result = kernel::X_ERROR_SUCCESS});
    return kernel::X_ERROR_IO_PENDING;
  }
  return kernel::X_ERROR_SUCCESS;
}

u32 XamUserCheckPrivilege_entry(u32 user_index, u32 mask, MappedU32 out_value) {
  // 0xFF is XUSER_INDEX_ANY.
  u32 signin_state = 0;
  if (user_index != 0xFF) {
    if (user_index >= 4) {
      return kernel::X_ERROR_INVALID_PARAMETER;
    }

    auto* profile = CurrentXAM().SignedInProfile(user_index);
    if (!profile) {
      return kernel::X_ERROR_NO_SUCH_USER;
    }
    signin_state = live::SigninState(live::ActiveConfig(), user_index, profile->GetSigninState());
  } else {
    for (u32 i = 0; i < 4; ++i) {
      if (auto* profile = CurrentXAM().SignedInProfile(i)) {
        signin_state = std::max(
            signin_state, live::SigninState(live::ActiveConfig(), i, profile->GetSigninState()));
      }
    }
  }

  // Offline profiles have no Live account, so Live-only privileges stay denied; the ones local and
  // split screen play need are granted (Black Ops II asks for 254 when a pad joins the lobby).
  const auto* grant_setting = GetXAMSettings().grant_local_privileges;
  const bool granted =
      live::PrivilegeGranted(signin_state, mask, !grant_setting || grant_setting->Get());
  {
    static std::mutex logged_mutex;
    static std::set<u32> logged;
    std::lock_guard lock(logged_mutex);
    if (logged.insert((user_index << 8) | (mask & 0xFF)).second) {
      REXXAM_INFO("XamUserCheckPrivilege: user {} privilege {} -> {}", user_index, mask,
                  granted ? "granted" : "denied");
    }
  }
  *out_value = granted ? 1 : 0;
  return kernel::X_ERROR_SUCCESS;
}

u32 XamUserContentRestrictionGetFlags_entry(u32 user_index, MappedU32 out_flags) {
  if (!CurrentXAM().SignedInProfile(user_index)) {
    return kernel::X_ERROR_NO_SUCH_USER;
  }

  *out_flags = 0;
  return kernel::X_ERROR_SUCCESS;
}

u32 XamUserContentRestrictionGetRating_entry(u32 user_index, [[maybe_unused]] u32 unk1,
                                             MappedU32 out_unk2, MappedU32 out_unk3) {
  if (!CurrentXAM().SignedInProfile(user_index)) {
    return kernel::X_ERROR_NO_SUCH_USER;
  }

  *out_unk2 = 0x3F;
  *out_unk3 = 0;
  return kernel::X_ERROR_SUCCESS;
}

u32 XamUserContentRestrictionCheckAccess_entry([[maybe_unused]] u32 user_index,
                                               [[maybe_unused]] u32 unk1, [[maybe_unused]] u32 unk2,
                                               [[maybe_unused]] u32 unk3, [[maybe_unused]] u32 unk4,
                                               MappedU32 out_unk5, u32 overlapped_ptr) {
  *out_unk5 = 1;

  if (overlapped_ptr) {
    CurrentTitle().overlapped_dispatcher.Complete(overlapped_ptr,
                                                  {.result = kernel::X_ERROR_SUCCESS});
  }

  return kernel::X_ERROR_SUCCESS;
}

u32 XamUserIsOnlineEnabled_entry(u32 user_index) {
  // Only player 1 reports online access; players 2 to 4 are offline-only profiles.
  return user_index == 0 ? 1 : 0;
}

u32 XamUserGetMembershipTier_entry(u32 user_index) {
  // The return value is the tier itself, never an error code: an error here
  // reads as a tier of 0x525 to the game. Profiles 2 to 4 are offline-only,
  // so they report no tier.
  if (user_index != 0 || !CurrentXAM().SignedInProfile(user_index)) {
    return 0 /* none */;
  }
  return 6 /* 6 appears to be Gold */;
}

// Local profile index for a XUID: the offline one, or player 1's online one while Live is on.
u32 XamUserGetIndexFromXUID_entry(u64 xuid, [[maybe_unused]] u32 flags, MappedU32 index_ptr) {
  if (!index_ptr) {
    return kernel::X_E_INVALIDARG;
  }
  u32 index = 0;
  if (!FindUserIndexForXuid(xuid, &index)) {
    return kernel::X_E_NO_SUCH_USER;
  }
  *index_ptr = index;
  return kernel::X_E_SUCCESS;
}

u32 XamUserGetMembershipTierFromXUID_entry(u64 xuid) {
  u32 index = 0;
  if (!FindUserIndexForXuid(xuid, &index)) {
    return 0;
  }
  return XamUserGetMembershipTier_entry(index);
}

u32 XamUserGetOnlineCountryFromXUID_entry([[maybe_unused]] u64 xuid) {
  // 103 = United States (XONLINE_COUNTRY_UNITED_STATES), the console default.
  return 103;
}

u32 XamUserIsGuest_entry([[maybe_unused]] u32 user_index) {
  // Every local profile here is a full offline profile, never a guest.
  return 0;
}

// Black Ops II (sub_825DB540) treats any result other than 0 or ERROR_IO_PENDING
// as failure. The old stub left r3 untouched, so it "returned" the user index:
// success for player 1 by accident, failure for players 2 to 4.
u32 XamUserGetAgeGroup_entry(u32 user_index, MappedU32 age_group_ptr, u32 overlapped_ptr) {
  kernel::X_RESULT result = kernel::X_ERROR_SUCCESS;
  if (user_index >= 4) {
    result = kernel::X_ERROR_INVALID_PARAMETER;
  } else if (!CurrentXAM().SignedInProfile(user_index)) {
    result = kernel::X_ERROR_NO_SUCH_USER;
  } else if (age_group_ptr) {
    *age_group_ptr = 2 /* XUSER_AGE_GROUP_ADULT */;
  }
  if (overlapped_ptr) {
    CurrentTitle().overlapped_dispatcher.Complete(overlapped_ptr, {.result = result});
    return kernel::X_ERROR_IO_PENDING;
  }
  return result;
}

u32 XamUserAreUsersFriends_entry(u32 user_index, [[maybe_unused]] u32 unk1,
                                 [[maybe_unused]] u32 unk2, MappedU32 out_value,
                                 u32 overlapped_ptr) {
  u32 are_friends = 0;
  kernel::X_RESULT result;

  if (user_index >= 4) {
    result = kernel::X_ERROR_INVALID_PARAMETER;
  } else {
    auto* user_profile = CurrentXAM().GetUserProfile(user_index);
    if (!user_profile) {
      result = kernel::X_ERROR_NO_SUCH_USER;
    } else if (user_profile->GetSigninState() == 0) {
      result = kernel::X_ERROR_NOT_LOGGED_ON;
    } else {
      are_friends = 0;
      result = kernel::X_ERROR_SUCCESS;
    }
  }

  if (out_value) {
    REX_ASSERT(!overlapped_ptr);
    *out_value = result == kernel::X_ERROR_SUCCESS ? are_friends : 0;
    return result;
  } else if (overlapped_ptr) {
    REX_ASSERT(!out_value);
    CurrentTitle().overlapped_dispatcher.Complete(
        overlapped_ptr,
        {.result = result == kernel::X_ERROR_SUCCESS ? kernel::X_ERROR_SUCCESS
                                                     : kernel::X_ERROR_FUNCTION_FAILED,
         .extended_error = kernel::XHRESULTFromWin32(result),
         .length = result == kernel::X_ERROR_SUCCESS ? are_friends : 0});
    return kernel::X_ERROR_IO_PENDING;
  } else {
    REX_ASSERT_ALWAYS();
    return kernel::X_ERROR_INVALID_PARAMETER;
  }
}

u32 XamShowSigninUI_entry([[maybe_unused]] u32 unk, [[maybe_unused]] u32 unk_mask) {
  // XN_SYS_SIGNINCHANGED
  CurrentTitle().notifier.BroadcastNotification(0x0000000A, CurrentXAM().GetSignedInUserMask());
  // XN_SYS_UI with the UI off.
  CurrentTitle().notifier.BroadcastNotification(0x00000009, 0);
  return kernel::X_ERROR_SUCCESS;
}

struct X_ACHIEVEMENT_UNLOCK_TIME {
  be_u32 unk_0;
  be_u32 unk_4;
};

struct X_ACHIEVEMENT_DETAILS {
  be_u32 id;
  be_u32 label_ptr;
  be_u32 description_ptr;
  be_u32 unachieved_ptr;
  be_u32 image_id;
  be_u32 gamerscore;
  X_ACHIEVEMENT_UNLOCK_TIME unlock_time;
  be_u32 flags;

  static const size_t kStringBufferSize = 464;
};
REX_STATIC_ASSERT_SIZE(X_ACHIEVEMENT_DETAILS, 36);

class AchievementItemList {
 public:
  struct AchievementDetails {
    u32 id;
    std::u16string label;
    std::u16string description;
    std::u16string unachieved;
    u32 image_id;
    u32 gamerscore;
    struct {
      u32 unk_0;
      u32 unk_4;
    } unlock_time;
    u32 flags;
  };

  AchievementItemList(size_t items_per_enumerate, u32 flags)
      : items_per_enumerate_(items_per_enumerate), flags_(flags) {}

  void Append(AchievementDetails item) { items_.push_back(std::move(item)); }

  u32 Write(u32 buffer_ptr, u8* buffer_data, u32* written_count) {
    size_t count = std::min(items_.size() - current_item_, items_per_enumerate_);
    if (!count) {
      return kernel::X_ERROR_NO_MORE_FILES;
    }

    auto details = reinterpret_cast<X_ACHIEVEMENT_DETAILS*>(buffer_data);
    size_t string_offset = items_per_enumerate_ * sizeof(X_ACHIEVEMENT_DETAILS);
    auto string_buffer =
        StringBuffer{buffer_ptr + static_cast<u32>(string_offset), &buffer_data[string_offset],
                     count * X_ACHIEVEMENT_DETAILS::kStringBufferSize};
    for (size_t i = 0; i < count; ++i, ++current_item_) {
      const auto& item = items_[current_item_];
      details[i].id = item.id;
      details[i].label_ptr = !!(flags_ & 1) ? AppendString(string_buffer, item.label) : 0;
      details[i].description_ptr =
          !!(flags_ & 2) ? AppendString(string_buffer, item.description) : 0;
      details[i].unachieved_ptr = !!(flags_ & 4) ? AppendString(string_buffer, item.unachieved) : 0;
      details[i].image_id = item.image_id;
      details[i].gamerscore = item.gamerscore;
      details[i].unlock_time.unk_0 = item.unlock_time.unk_0;
      details[i].unlock_time.unk_4 = item.unlock_time.unk_4;
      details[i].flags = item.flags;
    }

    if (written_count) {
      *written_count = static_cast<u32>(count);
    }

    return kernel::X_ERROR_SUCCESS;
  }

 private:
  struct StringBuffer {
    u32 ptr;
    u8* data;
    size_t remaining_bytes;
  };

  u32 AppendString(StringBuffer& sb, const std::u16string_view string) {
    size_t count = string.length() + 1;
    size_t size = count * sizeof(char16_t);
    if (size > sb.remaining_bytes) {
      REX_ASSERT_ALWAYS();
      return 0;
    }
    auto ptr = sb.ptr;
    rex::string::CopyAndSwapTruncating(reinterpret_cast<char16_t*>(sb.data), string, count);
    sb.ptr += static_cast<u32>(size);
    sb.data += size;
    sb.remaining_bytes -= size;
    return ptr;
  }

  size_t items_per_enumerate_;
  u32 flags_;
  std::vector<AchievementDetails> items_;
  size_t current_item_ = 0;
};

u32 XamUserCreateAchievementEnumerator_entry([[maybe_unused]] u32 title_id, u32 user_index,
                                             [[maybe_unused]] u32 xuid, u32 flags,
                                             [[maybe_unused]] u32 offset, u32 count,
                                             MappedU32 buffer_size_ptr, MappedU32 handle_ptr) {
  if (!count || !buffer_size_ptr || !handle_ptr) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  if (user_index >= 4) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  size_t entry_size = sizeof(X_ACHIEVEMENT_DETAILS);
  if (flags & 7) {
    entry_size += X_ACHIEVEMENT_DETAILS::kStringBufferSize;
  }

  if (buffer_size_ptr) {
    *buffer_size_ptr = static_cast<u32>(entry_size) * count;
  }

  AchievementItemList items(count, flags);

  // ACHIEVED and ACHIEVED_ONLINE, the flags a title tests for an earned achievement.
  constexpr u32 kAchievedFlags = 0x00030000;

  auto fill_unlock = [](AchievementItemList::AchievementDetails& item, u32 id) {
    u64 ft = CurrentXAM().GetAchievementManager().GetUnlockTime(id).value_or(0);
    if (ft) {
      item.flags |= kAchievedFlags;
      item.unlock_time.unk_0 = static_cast<u32>(ft & 0xFFFF'FFFF);
      item.unlock_time.unk_4 = static_cast<u32>(ft >> 32);
    }
  };

  const auto achievements = CurrentXAM().GetAchievementManager().ListAchievements();
  if (!achievements.empty()) {
    for (const auto& info : achievements) {
      auto item =
          AchievementItemList::AchievementDetails{info.id,
                                                  rex::string::ToUTF16(info.label),
                                                  rex::string::ToUTF16(info.description),
                                                  rex::string::ToUTF16(info.unachieved_description),
                                                  info.image_id,
                                                  info.gamerscore,
                                                  {0, 0},
                                                  info.flags};
      fill_unlock(item, info.id);
      items.Append(item);
    }
  } else {
    const std::unique_ptr<rex::filesystem::IXDBFTitleData> db = CurrentXAM().OpenTitleXDBF();
    if (db->IsValid()) {
      const rex::kernel::XLanguage language =
          db->GetSupportedLanguage(CurrentXAM().GetUserLanguage());
      for (const rex::filesystem::XDBFAchievementTableEntry& entry : db->GetAchievements()) {
        auto item = AchievementItemList::AchievementDetails{
            entry.id,
            rex::string::ToUTF16(db->GetStringTableEntry(language, entry.label_id)),
            rex::string::ToUTF16(db->GetStringTableEntry(language, entry.description_id)),
            rex::string::ToUTF16(db->GetStringTableEntry(language, entry.unachieved_id)),
            entry.image_id,
            entry.gamerscore,
            {0, 0},
            entry.flags};
        fill_unlock(item, entry.id);
        items.Append(item);
      }
    }
  }

  kernel::X_HANDLE handle = kernel::kXInvalidHandleValue;
  auto result = CreateEnumerator(
      &handle, EnumeratorInit{user_index, 0xFB, 0xB000A, 0xB000B, 0},
      EnumeratorObject(
          count, entry_size,
          [items = std::move(items)](u32 buffer_ptr, u8* buffer_data, u32* written_count) mutable {
            return items.Write(buffer_ptr, buffer_data, written_count);
          }));
  if (result == kernel::X_STATUS_NO_MEMORY) {
    return kernel::X_ERROR_NOT_ENOUGH_MEMORY;
  }
  if (kernel::XFAILED(result)) {
    return result;
  }

  *handle_ptr = handle;
  return kernel::X_ERROR_SUCCESS;
}

namespace {

constexpr u32 kStatsMaxRows = 100;
constexpr u32 kStatsMaxSpecs = 10;
constexpr u32 kStatsAttrsInSpec = 64;
constexpr u32 kStatsSpecSize = 8 + kStatsAttrsInSpec * 2;
constexpr u32 kStatsResultsSize = 8;
constexpr u32 kStatsViewSize = 16;
constexpr u32 kStatsRowSize = 48;
constexpr u32 kStatsColumnSize = 24;

}  // namespace

u32 XamUserCreateStatsEnumerator_entry([[maybe_unused]] u32 title_id, [[maybe_unused]] u32 by_rank,
                                       [[maybe_unused]] u64 pivot, u32 row_count, u32 spec_count,
                                       MappedVoid specs_ptr, MappedU32 buffer_size_ptr,
                                       MappedU32 handle_ptr) {
  if (!row_count || row_count > kStatsMaxRows || !spec_count || spec_count > kStatsMaxSpecs ||
      !specs_ptr || !buffer_size_ptr || !handle_ptr) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  const u8* specs = specs_ptr.As<const u8*>();
  std::vector<u32> view_ids;
  u64 buffer_size = kStatsResultsSize;
  for (u32 i = 0; i < spec_count; ++i) {
    const u8* spec = specs + static_cast<size_t>(i) * kStatsSpecSize;
    const u32 column_count = *reinterpret_cast<const be_u32*>(spec + 4);
    if (column_count > kStatsAttrsInSpec) {
      return kernel::X_ERROR_INVALID_PARAMETER;
    }
    view_ids.push_back(*reinterpret_cast<const be_u32*>(spec));
    buffer_size += kStatsViewSize +
                   static_cast<u64>(row_count) * (kStatsRowSize + column_count * kStatsColumnSize);
  }

  EnumeratorObject stats(
      1, static_cast<size_t>(buffer_size),
      [view_ids = std::move(view_ids), delivered = false](u32 buffer_ptr, u8* buffer_data,
                                                          u32* written_count) mutable -> u32 {
        if (delivered) {
          return kernel::X_ERROR_NO_MORE_FILES;
        }
        delivered = true;
        const u32 view_count = static_cast<u32>(view_ids.size());
        std::memset(buffer_data, 0, kStatsResultsSize + view_count * kStatsViewSize);
        *reinterpret_cast<be_u32*>(buffer_data) = view_count;
        *reinterpret_cast<be_u32*>(buffer_data + 4) = buffer_ptr + kStatsResultsSize;
        for (u32 i = 0; i < view_count; ++i) {
          *reinterpret_cast<be_u32*>(buffer_data + kStatsResultsSize +
                                     static_cast<size_t>(i) * kStatsViewSize) = view_ids[i];
        }
        if (written_count) {
          *written_count = view_count;
        }
        return kernel::X_ERROR_SUCCESS;
      });
  stats.results_in_buffer = true;

  kernel::X_HANDLE handle = kernel::kXInvalidHandleValue;
  auto result = CreateEnumerator(&handle, EnumeratorInit{0xFF, 0, 0, 0, 0}, std::move(stats));
  if (result == kernel::X_STATUS_NO_MEMORY) {
    return kernel::X_ERROR_NOT_ENOUGH_MEMORY;
  }
  if (kernel::XFAILED(result)) {
    return result;
  }

  *buffer_size_ptr = static_cast<u32>(buffer_size);
  *handle_ptr = handle;
  return kernel::X_ERROR_SUCCESS;
}

u32 XamParseGamerTileKey_entry([[maybe_unused]] MappedU32 key_ptr, MappedU32 out1_ptr,
                               MappedU32 out2_ptr, MappedU32 out3_ptr) {
  *out1_ptr = 0xC0DE0001;
  *out2_ptr = 0xC0DE0002;
  *out3_ptr = 0xC0DE0003;
  return kernel::X_ERROR_SUCCESS;
}

u32 XamReadTileToTexture_entry([[maybe_unused]] u32 unknown, [[maybe_unused]] u32 title_id,
                               u64 tile_id, [[maybe_unused]] u32 user_index, MappedVoid buffer_ptr,
                               u32 stride, u32 height, u32 overlapped_ptr) {
  if (!tile_id) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  size_t size = static_cast<size_t>(stride) * static_cast<size_t>(height);
  std::memset(buffer_ptr, 0xFF, size);

  if (overlapped_ptr) {
    CurrentTitle().overlapped_dispatcher.Complete(overlapped_ptr,
                                                  {.result = kernel::X_ERROR_SUCCESS});
    return kernel::X_ERROR_IO_PENDING;
  }
  return kernel::X_ERROR_SUCCESS;
}

u32 XamWriteGamerTile_entry([[maybe_unused]] u32 arg1, [[maybe_unused]] u32 arg2,
                            [[maybe_unused]] u32 arg3, [[maybe_unused]] u32 arg4,
                            [[maybe_unused]] u32 arg5, u32 overlapped_ptr) {
  if (overlapped_ptr) {
    CurrentTitle().overlapped_dispatcher.Complete(overlapped_ptr,
                                                  {.result = kernel::X_ERROR_SUCCESS});
    return kernel::X_ERROR_IO_PENDING;
  }
  return kernel::X_ERROR_SUCCESS;
}

/** Size of the guest body of a session. */
constexpr u32 kSessionObjectSize = 4;

class SessionObject final : public kernel::IXAMObject {
 public:
  static constexpr u32 kTag = 0x53455353;

  [[nodiscard]] u32 GetTag() const override { return kTag; }
  bool SaveState(std::vector<u8>&) const override { return true; }  // no host state
};

const bool kSessionRestoreRegistered = (kernel::RegisterXAMRestore(
    SessionObject::kTag,
    [](const std::vector<u8>&) -> std::unique_ptr<kernel::IXAMObject> {
      return std::make_unique<SessionObject>();
    }), true);

u32 XamSessionCreateHandle_entry(MappedU32 handle_ptr) {
  kernel::ObjectBlock block = CurrentTitle().objects.AllocateObjectBlock(
      kSessionObjectSize, kernel::ObjectType::kXAM, kernel::ObjectBlockHeap::kSystem);
  if (!block.address) {
    return kernel::X_ERROR_NOT_ENOUGH_MEMORY;
  }
  Result<kernel::X_HANDLE> added =
      CurrentTitle().objects.Emplace<SessionObject>(kernel::AddOptions{{}, block});
  if (!added) {
    return kernel::X_ERROR_NOT_ENOUGH_MEMORY;
  }
  *handle_ptr = *added;
  return kernel::X_ERROR_SUCCESS;
}

u32 XamSessionRefObjByHandle_entry(u32 handle, MappedU32 obj_ptr) {
  auto& table = CurrentTitle().objects;
  auto object = table.Get<SessionObject>(handle);
  if (!object) {
    return kernel::X_ERROR_INVALID_HANDLE;
  }
  if (!table.Reference(object.GetSlot())) {
    return kernel::X_ERROR_INVALID_HANDLE;
  }
  *obj_ptr = object.GetGuestAddress();
  return kernel::X_ERROR_SUCCESS;
}

// The title passes (user, users_needed, flags); there is no sign-in dialog, so it behaves like
// XamShowSigninUI.
u32 XamShowSigninUIp_entry([[maybe_unused]] u32 user_index, u32 users_needed, u32 flags) {
  return XamShowSigninUI_entry(users_needed, flags);
}

// No profile flags are cached for the offline users.
u32 XamUserGetCachedUserFlags_entry([[maybe_unused]] u32 user_index) {
  return 0;
}

u32 XamUserGetOnlineLanguageFromXUID_entry([[maybe_unused]] u64 xuid) {
  return static_cast<u32>(CurrentXAM().GetUserLanguage());
}

// Local profiles store no tenure: a signed-in user reports tenure 0 with no milestone.
u32 XamUserGetUserTenure_entry(u32 user_index, MappedU32 tenure, MappedU32 milestone,
                               MappedU64 milestone_date, [[maybe_unused]] u32 overlapped) {
  if (!CurrentXAM().SignedInProfile(user_index)) {
    return kernel::X_E_INVALIDARG;
  }
  if (tenure) *tenure = 0;
  if (milestone) *milestone = 0;
  if (milestone_date) *milestone_date = 0;
  return kernel::X_E_SUCCESS;
}

// No Kinect binding: the first signed-in user is the one to sign in.
u32 XamUserNuiGetUserIndexForSignin_entry(MappedU32 index) {
  if (!index) {
    return kernel::X_E_INVALIDARG;
  }
  for (u32 i = 0; i < 4; ++i) {
    if (CurrentXAM().SignedInProfile(i)) {
      *index = i;
      return kernel::X_E_SUCCESS;
    }
  }
  return kernel::X_ERROR_ACCESS_DENIED;
}

}  // namespace xam
}  // namespace rex

REX_XAM_BODY(__imp__XamUserGetXUID, rex::xam::XamUserGetXUID_entry)
REX_XAM_BODY(__imp__XamUserGetSigninState, rex::xam::XamUserGetSigninState_entry)
REX_XAM_BODY(__imp__XamUserGetSigninInfo, rex::xam::XamUserGetSigninInfo_entry)
REX_XAM_BODY(__imp__XamUserGetName, rex::xam::XamUserGetName_entry)
REX_XAM_BODY(__imp__XamUserGetGamerTag, rex::xam::XamUserGetGamerTag_entry)
REX_XAM_BODY(__imp__XamUserReadProfileSettings, rex::xam::XamUserReadProfileSettings_entry)
REX_XAM_BODY(__imp__XamUserReadProfileSettingsEx, rex::xam::XamUserReadProfileSettingsEx_entry)
REX_XAM_BODY(__imp__XamUserWriteProfileSettings, rex::xam::XamUserWriteProfileSettings_entry)
REX_XAM_BODY(__imp__XamUserCheckPrivilege, rex::xam::XamUserCheckPrivilege_entry)
REX_XAM_BODY(__imp__XamUserContentRestrictionGetFlags,
             rex::xam::XamUserContentRestrictionGetFlags_entry)
REX_XAM_BODY(__imp__XamUserContentRestrictionGetRating,
             rex::xam::XamUserContentRestrictionGetRating_entry)
REX_XAM_BODY(__imp__XamUserContentRestrictionCheckAccess,
             rex::xam::XamUserContentRestrictionCheckAccess_entry)
REX_XAM_BODY(__imp__XamUserIsOnlineEnabled, rex::xam::XamUserIsOnlineEnabled_entry)
REX_XAM_BODY(__imp__XamUserGetMembershipTier, rex::xam::XamUserGetMembershipTier_entry)
REX_XAM_BODY(__imp__XamUserAreUsersFriends, rex::xam::XamUserAreUsersFriends_entry)
REX_XAM_BODY(__imp__XamShowSigninUI, rex::xam::XamShowSigninUI_entry)
REX_XAM_BODY(__imp__XamUserGetIndexFromXUID, rex::xam::XamUserGetIndexFromXUID_entry)
REX_XAM_BODY(__imp__XamUserGetMembershipTierFromXUID,
             rex::xam::XamUserGetMembershipTierFromXUID_entry)
REX_XAM_BODY(__imp__XamUserGetOnlineCountryFromXUID,
             rex::xam::XamUserGetOnlineCountryFromXUID_entry)
REX_XAM_BODY(__imp__XamUserIsGuest, rex::xam::XamUserIsGuest_entry)
REX_XAM_BODY(__imp__XamUserGetAgeGroup, rex::xam::XamUserGetAgeGroup_entry)
REX_XAM_BODY(__imp__XamUserCreateAchievementEnumerator,
             rex::xam::XamUserCreateAchievementEnumerator_entry)
REX_XAM_BODY(__imp__XamUserCreateStatsEnumerator, rex::xam::XamUserCreateStatsEnumerator_entry)
REX_XAM_BODY(__imp__XamParseGamerTileKey, rex::xam::XamParseGamerTileKey_entry)
REX_XAM_BODY(__imp__XamReadTileToTexture, rex::xam::XamReadTileToTexture_entry)
REX_XAM_BODY(__imp__XamWriteGamerTile, rex::xam::XamWriteGamerTile_entry)
REX_XAM_BODY(__imp__XamSessionCreateHandle, rex::xam::XamSessionCreateHandle_entry)
REX_XAM_BODY(__imp__XamSessionRefObjByHandle, rex::xam::XamSessionRefObjByHandle_entry)
REX_XAM_BODY(__imp__XamShowSigninUIp, rex::xam::XamShowSigninUIp_entry)
REX_XAM_BODY(__imp__XamUserGetCachedUserFlags, rex::xam::XamUserGetCachedUserFlags_entry)
REX_XAM_BODY(__imp__XamUserGetOnlineLanguageFromXUID,
             rex::xam::XamUserGetOnlineLanguageFromXUID_entry)
REX_XAM_BODY(__imp__XamUserGetUserTenure, rex::xam::XamUserGetUserTenure_entry)
REX_XAM_BODY(__imp__XamUserNuiGetUserIndexForSignin,
             rex::xam::XamUserNuiGetUserIndexForSignin_entry)
