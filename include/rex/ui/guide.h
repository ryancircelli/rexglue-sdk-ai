/**
 * @file        rex/ui/guide.h
 * @brief       In-game Guide (Xbox button menu): page registration API.
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * The Guide is a Blades-style overlay that opens on the controller's Guide
 * button (or F1 / Home). It shows blades (tabs); each blade lists the pages
 * registered into it, and each page holds items. The core fills the System,
 * Controllers and Leave Game blades; a game adds its own pages, usually to the
 * "Game" blade, at startup:
 *
 *   namespace guide = rex::ui::guide;
 *   guide::Page page;
 *   page.id = "mygame.settings";
 *   page.title = "My Game";
 *   page.items = {
 *       guide::Toggle("Show FPS", [] { return g_show_fps; }, [](bool on) { g_show_fps = on; },
 *                     "Draws the frame rate in the corner."),
 *       guide::Choice("Quality", {"Low", "High"}, [] { return g_q; }, [](int i) { g_q = i; }),
 *       guide::Cvar("gpu.vsync"),                   // type taken from the setting
 *       guide::Action("Max points", [] { GivePoints(); }).InGroup("Cheats"),
 *   };
 *   guide::RegisterPage(std::move(page));
 *
 * Threading: getters, setters and actions run on the UI thread, once per drawn
 * frame for getters. Hand anything that must touch guest state over to the
 * game's own thread (a queue drained each game frame works well).
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/platform.h>

namespace rex::ui::guide {

enum class ItemType { kToggle, kChoice, kSlider, kAction, kInfo };

struct Item {
  ItemType type = ItemType::kInfo;
  std::string label;
  // Shown in the description pane when the item is highlighted.
  std::string description;
  // Optional: a picture (PNG path) shown above the description when the item is highlighted.
  std::string image;
  // Items of one page with the same group are listed under that group's own
  // entry in the blade (e.g. "Cheats"). Empty: the page title.
  std::string group;

  // kToggle
  std::function<bool()> get_bool;
  std::function<void(bool)> set_bool;
  // kChoice: choices are the shown names; get/set use indices into it.
  std::vector<std::string> choices;
  std::function<int()> get_index;
  std::function<void(int)> set_index;
  std::string unmatched_choice;  // displayed when get_index returns -1
  bool log_choice = true;         // false when the setter reports successful changes
  // kSlider
  double min = 0.0;
  double max = 1.0;
  double step = 1.0;
  std::string format = "%.0f";  // printf format for the value
  std::function<double()> get_value;
  std::function<void(double)> set_value;
  // kAction: run on A. Text the action shows as its value ("Run" when empty).
  std::function<void()> action;
  // kInfo (and optional value text for kAction)
  std::function<std::string()> text;

  // Optional: greyed out and not selectable when this returns false.
  std::function<bool()> enabled;
  // Optional: the item is left out entirely when this returns false.
  std::function<bool()> visible;
  // Set by the setting builders: the setting the item is bound to.
  std::string cvar;

  Item&& InGroup(std::string name) && {
    group = std::move(name);
    return std::move(*this);
  }
  Item&& Describe(std::string text_) && {
    description = std::move(text_);
    return std::move(*this);
  }
  Item&& EnabledWhen(std::function<bool()> fn) && {
    enabled = std::move(fn);
    return std::move(*this);
  }
  Item&& VisibleWhen(std::function<bool()> fn) && {
    visible = std::move(fn);
    return std::move(*this);
  }
};

// ---- Item builders bound to getters/setters --------------------------------
REX_UI_API Item Toggle(std::string label, std::function<bool()> get, std::function<void(bool)> set,
            std::string description = {});
REX_UI_API Item Choice(std::string label, std::vector<std::string> choices, std::function<int()> get,
            std::function<void(int)> set, std::string description = {});
REX_UI_API Item Slider(std::string label, double min, double max, double step, std::function<double()> get,
            std::function<void(double)> set, std::string description = {},
            std::string format = "%.0f");
REX_UI_API Item Action(std::string label, std::function<void()> run, std::string description = {});
REX_UI_API Item Info(std::string label, std::function<std::string()> text, std::string description = {});

// ---- Item builders bound to a setting (REX_SETTING, by full name like "gpu.vsync") -----------------------------
// The item reads and writes the setting by name. When the setting does not exist the
// item is hidden (so one declarative list can name cvars only some games have).
// label/description default to the setting's name/description.
//
// Cvar(): the type comes from the setting: bool -> toggle, allowed values ->
// choice, numeric with a range -> slider, anything else -> info.
REX_UI_API Item Cvar(std::string name, std::string label = {}, std::string description = {});
REX_UI_API Item CvarToggle(std::string name, std::string label = {}, std::string description = {});
// values: what is written to the setting; labels: what is shown (defaults to values).
REX_UI_API Item CvarChoice(std::string name, std::vector<std::string> values,
                std::vector<std::string> labels = {}, std::string label = {},
                std::string description = {});
// One row for several settings: labels[i] names bundles[i] (setting, value) pairs. Shows the bundle all its settings
// currently match, else "Custom" (custom values are never rewritten); picking a bundle sets each of its settings.
REX_UI_API Item CvarPreset(std::vector<std::string> labels,
                           std::vector<std::vector<std::pair<std::string, std::string>>> bundles,
                           std::string label, std::string description = {});
REX_UI_API Item CvarSlider(std::string name, double min, double max, double step, std::string label = {},
                std::string description = {}, std::string format = "%.0f");

// ---- Pages -----------------------------------------------------------------
// Built-in blade names. Any other name adds a new blade (after Game).
inline constexpr std::string_view kBladeGame = "Game";
inline constexpr std::string_view kBladeSystem = "System";
inline constexpr std::string_view kBladeControllers = "Controllers";
inline constexpr std::string_view kBladeLeave = "Leave Game";

struct Page {
  std::string id;     // unique; registering the same id again replaces the page
  std::string title;  // entry name in the blade
  std::string blade = std::string(kBladeGame);
  int order = 0;      // lower first, within the blade
  std::string description;  // shown when the page entry is highlighted
  std::vector<Item> items;
  // Called once when this page becomes active in the Guide, including when
  // the Guide opens directly on it. Dynamic pages can refresh external data.
  std::function<void()> on_enter;
  // Optional: called every frame the page is shown, instead of items (for
  // lists that change, like connected controllers).
  std::function<std::vector<Item>()> build;
};

REX_UI_API void RegisterPage(Page page);
REX_UI_API void UnregisterPage(std::string_view id);
REX_UI_API void ClearPages();
// Snapshot of the registered pages, sorted by blade order then page order.
REX_UI_API std::vector<Page> Pages();

// Packages can expose reusable dynamic list pages (toggle/action/info rows).
// A manifest page with type="list" names the matching source id.
using ListProvider = std::function<std::vector<Item>()>;
using ListEnterCallback = std::function<void()>;
REX_UI_API void RegisterListProvider(std::string source, ListProvider provider,
                                     ListEnterCallback on_enter = {});
REX_UI_API bool HasListProvider(std::string_view source);
REX_UI_API void UnregisterListProvider(std::string_view source);
REX_UI_API void ClearListProviders();
REX_UI_API void EnterList(std::string_view source);
REX_UI_API std::vector<Item> BuildList(std::string_view source);

// Logs "[guide] <text>" at INFO. Items the core changes log through this, so
// tests can see what the Guide did.
REX_UI_API void LogChange(std::string_view label, std::string_view value);

// The game window's real full-screen state, for pages that show a window mode
// item. The app sets the window hooks once its window exists; before that (or
// without a window) WindowFullscreen() returns `fallback` and
// SetWindowFullscreen() returns false so the caller can fall back to the
// `fullscreen` setting.
REX_UI_API void SetWindowHooks(std::function<bool()> is_fullscreen, std::function<void(bool)> set_fullscreen);
REX_UI_API bool WindowFullscreen(bool fallback);
REX_UI_API bool SetWindowFullscreen(bool on);

}  // namespace rex::ui::guide
