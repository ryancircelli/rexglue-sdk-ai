// SPDX-License-Identifier: 0BSD
// HideSettingsInMenu keeps a growing set of names out of the settings overlay.
#include "rex_test.h"

#include <rex/settings_registry.h>
#include <rex/ui/hidden_settings.h>

using rex::ui::HideSettingsInMenu;
using rex::ui::IsSettingHiddenInMenu;

REX_TEST_CASE("HideSettingsInMenu accumulates names and never un-hides", "[ui]") {
  CHECK_FALSE(IsSettingHiddenInMenu("hide_test.a"));
  HideSettingsInMenu({"hide_test.a", "not_a_registered.setting"});
  CHECK(IsSettingHiddenInMenu("hide_test.a"));
  CHECK(IsSettingHiddenInMenu("not_a_registered.setting"));
  CHECK_FALSE(IsSettingHiddenInMenu("hide_test.b"));
  HideSettingsInMenu({"hide_test.b"});
  HideSettingsInMenu({});
  CHECK(IsSettingHiddenInMenu("hide_test.a"));
  CHECK(IsSettingHiddenInMenu("hide_test.b"));
}

REX_TEST_CASE("HideSettingsInMenu hides the setting an old name now means", "[ui]") {
  REX_SETTINGS().AddAlias("hide_test_old_name", "hide_test.new_name");
  HideSettingsInMenu({"hide_test_old_name"});
  CHECK(IsSettingHiddenInMenu("hide_test.new_name"));
}
