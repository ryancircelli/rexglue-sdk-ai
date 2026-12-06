/**
 * @file        kernel/kernel_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/types.h>

namespace rex::kernel {

class REX_KERNEL_API KernelSettings final : public SettingOwner {
 public:
  REX_SETTING(bool, headless, false, "System dialogs answer at once without showing", kNoSave);
  REX_SETTING(u32, user_language, 1, "XLanguage ID, 0 follows the host language", kUntilLaunch);
  REX_SETTING(u32, user_country, 103, "Console country code", kUntilLaunch);
  REX_SETTING(u32, license_mask, 0, "Content license mask", kUntilLaunch);
  REX_SETTING(std::string, command_line, "", "Arguments the title sees after default.xex",
              kUntilLaunch, kNoSave);
  REX_SETTING(bool, xam_grant_local_privileges, true,
              "Grant local profiles the multiplayer and communications privileges (false denies "
              "all)");
  REX_SETTING(u32, local_profile_count, 1, "Local profiles signed in at boot (1 to 4)", Range{1, 4},
              kUntilLaunch);
  REX_SETTING(std::string, local_profile_2_name, "Player 2", "Gamertag of local profile 2",
              kUntilLaunch);
  REX_SETTING(std::string, local_profile_3_name, "Player 3", "Gamertag of local profile 3",
              kUntilLaunch);
  REX_SETTING(std::string, local_profile_4_name, "Player 4", "Gamertag of local profile 4",
              kUntilLaunch);

  REX_SETTING(std::string, load_savepoint, "",
              "Save point file the launch continues from instead of starting the title (macOS; "
              "REX_LOAD_SAVEPOINT overrides)",
              kUntilLaunch);

  KernelSettings();
};

}  // namespace rex::kernel
