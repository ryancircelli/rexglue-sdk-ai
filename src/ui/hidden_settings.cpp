// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/hidden_settings.cpp
 * @brief       The settings HideSettingsInMenu keeps out of the settings overlay.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <rex/ui/hidden_settings.h>

#include <mutex>
#include <set>

#include <rex/settings_registry.h>

namespace rex::ui {

namespace {

std::mutex g_hidden_mutex;

std::set<std::string, std::less<>>& HiddenSettings() {
  static std::set<std::string, std::less<>> hidden;
  return hidden;
}

}  // namespace

void HideSettingsInMenu(const std::vector<std::string>& names) {
  std::lock_guard lock(g_hidden_mutex);
  for (const std::string& name : names) {
    HiddenSettings().insert(name);
    if (std::string resolved = REX_SETTINGS().ResolveAlias(name);
        !resolved.empty() && resolved != name) {
      HiddenSettings().insert(std::move(resolved));
    }
  }
}

bool IsSettingHiddenInMenu(std::string_view name) {
  std::lock_guard lock(g_hidden_mutex);
  return HiddenSettings().contains(name);
}

}  // namespace rex::ui
