// SPDX-License-Identifier: 0BSD
// Guide > System > Split Screen (ui/overlay/split_screen_page.h).
#include "ui/overlay/split_screen_page.h"

#include <cstdlib>
#include <format>
#include <string>

#include <rex/instance_env.h>
#include <rex/settings_registry.h>

namespace rex::ui {

namespace ss = rex::split_screen;

SplitScreenPageHooks SplitScreenPageHooks::FromProcess(std::function<void()> quit) {
  SplitScreenPageHooks hooks;
  hooks.quit = std::move(quit);
  hooks.role = ss::CurrentRole();
  if (const char* session = std::getenv(ss::kEnvSession)) hooks.session = session;
  hooks.copy_index = InstanceIndex();
  hooks.copy_count = InstanceCount();
  return hooks;
}

namespace {

ss::Audio SavedAudio() {
  auto found = REX_SETTINGS().Find(ss::kAudioSetting);
  return ss::ParseAudio(found ? (*found)->GetText() : std::string());
}

std::string CopyText(const SplitScreenPageHooks& hooks) {
  if (hooks.role == ss::Role::kSolo || hooks.copy_index < 0) return "Solo (1 Copy)";
  if (hooks.copy_count > 0) return std::format("Copy {} of {}", hooks.copy_index + 1, hooks.copy_count);
  return std::format("Copy {}", hooks.copy_index + 1);
}

}  // namespace

std::vector<guide::Item> SplitScreenItems(const SplitScreenPageHooks& hooks) {
  using namespace guide;
  std::vector<Item> items;
  items.push_back(Info("This Copy", [text = CopyText(hooks)] { return text; },
                       "How many copies of this game are running side by side for System Link."));

  const bool solo = hooks.role == ss::Role::kSolo;
  for (int copies = ss::kMinCopies; copies <= ss::kMenuMaxCopies; ++copies) {
    const std::string label = std::format("Launch {} Copies", copies);
    Item launch = Action(
        label,
        [hooks, copies, label] {
          if (!ss::PickPortOffset(copies, hooks.port_free)) {
            LogChange("Split Screen", "no free System Link ports; staying solo");
            return;
          }
          const ss::Audio audio = SavedAudio();
          ss::SetRequest({copies, audio});
          LogChange("Split Screen", std::format("{} (audio {})", label, ss::AudioValue(audio)));
          if (hooks.quit) hooks.quit();
        },
        std::format("Restarts the game as {} copies tiled across this display, joined by System Link: each copy "
                    "keeps its own controller, profile and saves. Unsaved progress is lost. Only this time: the "
                    "next normal launch is solo again.",
                    copies));
    launch.visible = [solo] { return solo; };
    items.push_back(std::move(launch));
  }

  const bool group = hooks.role == ss::Role::kCoordinator || hooks.role == ss::Role::kSibling;
  Item stop = Action(
      "Stop Extra Copies / Return to Solo",
      [hooks] {
        if (hooks.role == ss::Role::kSibling) {
          auto asked = ss::AskCoordinatorForSolo(hooks.session);
          LogChange("Split Screen", asked ? std::string("return to solo asked of copy 1")
                                          : "return to solo failed: " + asked.error().message);
          return;
        }
        ss::SetRequest({1, SavedAudio()});
        LogChange("Split Screen", "return to solo");
        if (hooks.quit) hooks.quit();
      },
      "Closes the other copies and restarts this game as a single copy.");
  stop.visible = [group] { return group; };
  items.push_back(std::move(stop));

  Item external = Info(
      "Started By", [] { return std::string("Another Launcher"); },
      "These copies were started by another launcher; close them from there or quit each copy.");
  external.visible = [external_role = hooks.role == ss::Role::kExternal] { return external_role; };
  items.push_back(std::move(external));

  items.push_back(CvarChoice(ss::kAudioSetting, {"first", "all"}, {"First Copy Only", "All Copies"},
                             "Split-Screen Audio",
                             "Which copies play sound when several run side by side. Takes effect the next time "
                             "copies are launched."));
  return items;
}

guide::Page SplitScreenPage(const SplitScreenPageHooks& hooks) {
  guide::Page page;
  page.id = "rex.split_screen";
  page.title = "Split Screen";
  page.blade = std::string(guide::kBladeSystem);
  page.order = 20;
  page.description = "Play System Link against yourself: run 2 to 4 copies of this game side by side.";
  page.items = SplitScreenItems(hooks);
  return page;
}

}  // namespace rex::ui
