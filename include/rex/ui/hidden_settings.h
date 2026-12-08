// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/hidden_settings.h
 * @brief       Settings a title keeps out of the settings overlay.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <rex/platform.h>

namespace rex::ui {

/**
 * Leaves the named settings out of the settings overlay: not shown and not editable there. The
 * settings keep working (config file, command line, console). Old flat names resolve through the
 * settings aliases. Names not registered yet stay hidden once registered. Additive; nothing
 * un-hides. Any thread may call it, before or after the overlay exists.
 */
REX_UI_API void HideSettingsInMenu(const std::vector<std::string>& names);

/** Returns true when `name` (or the old name of it) was passed to HideSettingsInMenu. */
REX_UI_API bool IsSettingHiddenInMenu(std::string_view name);

}  // namespace rex::ui
