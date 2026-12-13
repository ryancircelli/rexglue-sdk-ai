// SPDX-License-Identifier: 0BSD
// Guide > System > Split Screen (ui/overlay/split_screen_page.h): rows per role, one-shot actions, the saved audio
// choice.
#include "rex_test.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <rex/path_settings.h>
#include <rex/settings_registry.h>
#include <rex/split_screen.h>
#include <rex/ui/ui_system.h>

#include "ui/overlay/split_screen_page.h"

namespace ss = rex::split_screen;
namespace guide = rex::ui::guide;
using rex::ui::SplitScreenPageHooks;

namespace {

struct Harness {
  Harness() {
    (void)ss::TakeRequest();
#if !defined(_WIN32)
    const long pid = long(getpid());
#else
    const long pid = 0;
#endif
    dir = std::filesystem::temp_directory_path() / std::format("rex-split-screen-page-{}", pid);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    old_config = REX_PATHS().config_file.Get();
    REQUIRE(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, (dir / "game.toml").string()));
    REQUIRE(REX_SETTINGS().Register(ui_settings));
  }
  ~Harness() {
    REX_SETTINGS().Unregister(ui_settings);
    (void)REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, old_config.string());
    (void)ss::TakeRequest();
    std::filesystem::remove_all(dir);
  }

  SplitScreenPageHooks Hooks(ss::Role role, int index = -1, int count = -1) {
    SplitScreenPageHooks hooks;
    hooks.quit = [this] { ++quits; };
    hooks.port_free = [this](uint16_t) { return ports_free; };
    hooks.role = role;
    hooks.session = dir;
    hooks.copy_index = index;
    hooks.copy_count = count;
    return hooks;
  }

  std::filesystem::path dir;
  std::filesystem::path old_config;
  rex::ui::UISettings ui_settings;
  int quits = 0;
  bool ports_free = true;
};

std::vector<std::string> Visible(const std::vector<guide::Item>& items) {
  std::vector<std::string> out;
  for (const guide::Item& item : items) {
    if (!item.visible || item.visible()) out.push_back(item.label);
  }
  return out;
}

const guide::Item& Find(const std::vector<guide::Item>& items, std::string_view label) {
  for (const guide::Item& item : items) {
    if (item.label == label) return item;
  }
  FAIL("no item " << label);
  return items.front();
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

}  // namespace

REX_TEST_CASE("Split Screen page lives in the System blade", "[ui][guide][split_screen]") {
  Harness h;
  const guide::Page page = rex::ui::SplitScreenPage(h.Hooks(ss::Role::kSolo));
  CHECK(page.id == "rex.split_screen");
  CHECK(page.title == "Split Screen");
  CHECK(page.blade == guide::kBladeSystem);
  CHECK(page.order == 20);  // after Display (0) and Audio (10)
  CHECK_FALSE(page.items.empty());
}

REX_TEST_CASE("Split Screen solo run offers Launch 2-4 Copies and the audio choice", "[ui][guide][split_screen]") {
  Harness h;
  const auto items = rex::ui::SplitScreenItems(h.Hooks(ss::Role::kSolo));
  CHECK(Visible(items) == std::vector<std::string>{"This Copy", "Launch 2 Copies", "Launch 3 Copies",
                                                   "Launch 4 Copies", "Split-Screen Audio"});
  CHECK(Find(items, "This Copy").text() == "Solo (1 Copy)");
  CHECK(Find(items, "Launch 2 Copies").type == guide::ItemType::kAction);
  const guide::Item& audio = Find(items, "Split-Screen Audio");
  CHECK(audio.type == guide::ItemType::kChoice);
  CHECK(audio.choices == std::vector<std::string>{"First Copy Only", "All Copies"});
  CHECK(audio.get_index() == 0);  // default: First Copy Only
}

REX_TEST_CASE("Split Screen launch is a one-shot request that quits the app", "[ui][guide][split_screen]") {
  Harness h;
  const auto items = rex::ui::SplitScreenItems(h.Hooks(ss::Role::kSolo));
  Find(items, "Launch 3 Copies").action();
  CHECK(h.quits == 1);
  CHECK(ss::TakeRequest() == ss::Request{3, ss::Audio::kFirstCopyOnly});
  CHECK_FALSE(ss::TakeRequest());  // nothing sticks for the next run

  // No free System Link ports: the game keeps running solo.
  h.ports_free = false;
  Find(items, "Launch 4 Copies").action();
  CHECK(h.quits == 1);
  CHECK_FALSE(ss::PeekRequest());
}

REX_TEST_CASE("Split Screen audio choice is saved and used by the next launch", "[ui][guide][split_screen]") {
  Harness h;
  const auto items = rex::ui::SplitScreenItems(h.Hooks(ss::Role::kSolo));
  const guide::Item& audio = Find(items, "Split-Screen Audio");
  audio.set_index(1);
  CHECK(h.ui_settings.split_screen_audio.Get() == "all");
  CHECK(audio.get_index() == 1);
  const std::string saved = ReadFile(h.dir / "game.toml");
  CHECK(saved.find("split_screen_audio") != std::string::npos);
  CHECK(saved.find("all") != std::string::npos);

  Find(items, "Launch 2 Copies").action();
  CHECK(ss::TakeRequest() == ss::Request{2, ss::Audio::kAllCopies});

  audio.set_index(0);
  CHECK(h.ui_settings.split_screen_audio.Get() == "first");
  CHECK(ReadFile(h.dir / "game.toml").find("first") != std::string::npos);
}

REX_TEST_CASE("Split Screen copy 0 returns to solo", "[ui][guide][split_screen]") {
  Harness h;
  const auto items = rex::ui::SplitScreenItems(h.Hooks(ss::Role::kCoordinator, 0, 3));
  CHECK(Visible(items) ==
        std::vector<std::string>{"This Copy", "Stop Extra Copies / Return to Solo", "Split-Screen Audio"});
  CHECK(Find(items, "This Copy").text() == "Copy 1 of 3");
  Find(items, "Stop Extra Copies / Return to Solo").action();
  CHECK(h.quits == 1);
  CHECK(ss::TakeRequest() == ss::Request{1, ss::Audio::kFirstCopyOnly});
}

REX_TEST_CASE("Split Screen sibling asks copy 0 to return to solo", "[ui][guide][split_screen]") {
  Harness h;
  const auto items = rex::ui::SplitScreenItems(h.Hooks(ss::Role::kSibling, 2, 4));
  CHECK(Visible(items) ==
        std::vector<std::string>{"This Copy", "Stop Extra Copies / Return to Solo", "Split-Screen Audio"});
  CHECK(Find(items, "This Copy").text() == "Copy 3 of 4");
  Find(items, "Stop Extra Copies / Return to Solo").action();
  CHECK(h.quits == 0);  // copy 0 stops this copy
  CHECK_FALSE(ss::PeekRequest());
  CHECK(std::filesystem::exists(h.dir / ss::kReturnToSoloFile));
}

REX_TEST_CASE("Split Screen leaves copies of another launcher alone", "[ui][guide][split_screen]") {
  Harness h;
  const auto items = rex::ui::SplitScreenItems(h.Hooks(ss::Role::kExternal, 1, 2));
  CHECK(Visible(items) == std::vector<std::string>{"This Copy", "Started By", "Split-Screen Audio"});
  CHECK(Find(items, "This Copy").text() == "Copy 2 of 2");
}

REX_TEST_CASE("Split Screen hooks read this process's role", "[ui][guide][split_screen]") {
  const SplitScreenPageHooks hooks = SplitScreenPageHooks::FromProcess({});
  CHECK(hooks.role == ss::Role::kSolo);
  CHECK(hooks.copy_index == -1);
}
