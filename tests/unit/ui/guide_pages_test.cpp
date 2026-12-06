// SPDX-License-Identifier: 0BSD
// The Guide page registry and the item builders bound to settings.
#include "rex_test.h"

#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui/guide.h>

namespace guide = rex::ui::guide;

namespace {

class GuideOwner final : public rex::SettingOwner {
 public:
  GuideOwner() : SettingOwner("guidetest") {}

  REX_SETTING(bool, flag, false, "A flag");
  REX_SETTING(std::string, mode, "low", "Quality mode", rex::Allowed("low", "high"));
  REX_SETTING(rex::i32, count, 4, "A counted value", rex::Range{1, 8});
  REX_SETTING(std::string, name, "", "A free text");
};

struct Harness {
  Harness() { REQUIRE(REX_SETTINGS().Register(owner)); }
  ~Harness() { REX_SETTINGS().Unregister(owner); }
  GuideOwner owner;
};

}  // namespace

REX_TEST_CASE("Guide pages sort by blade then order and replace by id", "[ui][guide]") {
  guide::Page leave;
  leave.id = "guidetest.leave";
  leave.blade = std::string(guide::kBladeLeave);
  guide::Page sys_b;
  sys_b.id = "guidetest.b";
  sys_b.blade = std::string(guide::kBladeSystem);
  sys_b.order = 5;
  guide::Page sys_a = sys_b;
  sys_a.id = "guidetest.a";
  sys_a.order = 1;
  guide::Page game;
  game.id = "guidetest.game";
  game.blade = "Zeta";
  guide::RegisterPage(leave);
  guide::RegisterPage(sys_b);
  guide::RegisterPage(sys_a);
  guide::RegisterPage(game);

  std::vector<std::string> ids;
  for (const guide::Page& page : guide::Pages()) {
    if (page.id.starts_with("guidetest.")) ids.push_back(page.id);
  }
  CHECK(ids == std::vector<std::string>{"guidetest.game", "guidetest.a", "guidetest.b",
                                        "guidetest.leave"});

  sys_a.title = "Replaced";
  guide::RegisterPage(sys_a);
  guide::UnregisterPage("guidetest.b");
  size_t found = 0;
  for (const guide::Page& page : guide::Pages()) {
    if (page.id == "guidetest.a") CHECK(page.title == "Replaced");
    if (page.id.starts_with("guidetest.")) ++found;
  }
  CHECK(found == 3);
  for (const char* id : {"guidetest.a", "guidetest.leave", "guidetest.game"}) {
    guide::UnregisterPage(id);
  }
}

REX_TEST_CASE("Guide Cvar items take their type from the setting", "[ui][guide]") {
  Harness h;
  guide::Item flag = guide::Cvar("guidetest.flag");
  guide::Item mode = guide::Cvar("guidetest.mode");
  guide::Item count = guide::Cvar("guidetest.count");
  guide::Item text = guide::Cvar("guidetest.name");
  guide::Item missing = guide::Cvar("guidetest.nothing");
  CHECK(flag.type == guide::ItemType::kToggle);
  CHECK(mode.type == guide::ItemType::kChoice);
  CHECK(count.type == guide::ItemType::kSlider);
  CHECK(count.min == 1.0);
  CHECK(count.max == 8.0);
  CHECK(text.type == guide::ItemType::kInfo);
  CHECK(text.text() == "default");
  CHECK_FALSE(missing.visible());
  CHECK(flag.visible());
  CHECK(flag.label == "Flag");

  flag.set_bool(true);
  CHECK(h.owner.flag.Get());
  CHECK(flag.get_bool());
  mode.set_index(1);
  CHECK(h.owner.mode.Get() == "high");
  CHECK(mode.get_index() == 1);
  count.set_value(6.0);
  CHECK(h.owner.count.Get() == 6);
  CHECK(count.get_value() == 6.0);
}

REX_TEST_CASE("Guide list providers run their entry callback on demand", "[ui][guide]") {
  int entered = 0;
  guide::RegisterListProvider("guidetest.dynamic", [] {
    return std::vector<guide::Item>{guide::Info("row", [] { return std::string("value"); })};
  }, [&] { ++entered; });
  CHECK(guide::BuildList("guidetest.dynamic").size() == 1);
  CHECK(entered == 0);
  guide::EnterList("guidetest.dynamic");
  CHECK(entered == 1);
  guide::UnregisterListProvider("guidetest.dynamic");
}
