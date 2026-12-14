// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/overlay/guide_pages.cpp
 * @brief       Guide page registry and item builders. See rex/ui/guide.h.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <rex/ui/guide.h>

#include "ui/overlay/guide_overlay.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

#include <rex/game_info.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

namespace rex::ui::guide {

namespace {

std::mutex& RegistryMutex() {
  static std::mutex mutex;
  return mutex;
}

std::vector<Page>& Registry() {
  static std::vector<Page> pages;
  return pages;
}

struct RegisteredListProvider {
  ListProvider build;
  ListEnterCallback on_enter;
};

std::unordered_map<std::string, RegisteredListProvider>& ListProviders() {
  static std::unordered_map<std::string, RegisteredListProvider> providers;
  return providers;
}

int BladeRank(std::string_view blade) {
  if (blade == kBladeGame) return 0;
  if (blade == kBladeSystem) return 100;
  if (blade == kBladeControllers) return 200;
  if (blade == kBladeLeave) return 300;
  return 50;
}

SettingBase* FindSetting(const std::string& name) {
  auto found = REX_SETTINGS().Find(name);
  return found ? *found : nullptr;
}

bool CvarExists(const std::string& name) {
  return FindSetting(name) != nullptr;
}

std::string CvarValue(const std::string& name) {
  const SettingBase* setting = FindSetting(name);
  return setting ? setting->GetText() : std::string();
}

std::string CvarLabel(const std::string& name, std::string label) {
  if (!label.empty()) return label;
  // "gpu.vsync_interval" -> "Vsync interval"
  std::string out = name.substr(name.find('.') == std::string::npos ? 0 : name.find('.') + 1);
  std::replace(out.begin(), out.end(), '_', ' ');
  if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
  return out;
}

std::string CvarDescription(const std::string& name, std::string description) {
  if (!description.empty()) return description;
  const SettingBase* setting = FindSetting(name);
  if (!setting) return {};
  std::string out(setting->GetHelp());
  if (setting->GetConstraints().life == SettingLife::kRestart) {
    out += " (takes effect after a restart)";
  }
  return out;
}

bool ParseNumber(const std::string& text, double& out) {
  char* end = nullptr;
  out = std::strtod(text.c_str(), &end);
  return end && end != text.c_str();
}

std::string FormatNumber(double value, bool integral) {
  if (integral) return std::to_string(static_cast<long long>(std::llround(value)));
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%g", value);
  return buf;
}

}  // namespace

namespace {
std::mutex g_window_mutex;
std::function<bool()> g_window_is_fullscreen;
std::function<void(bool)> g_window_set_fullscreen;
}  // namespace

void SetWindowHooks(std::function<bool()> is_fullscreen, std::function<void(bool)> set_fullscreen) {
  std::lock_guard lock(g_window_mutex);
  g_window_is_fullscreen = std::move(is_fullscreen);
  g_window_set_fullscreen = std::move(set_fullscreen);
}

bool WindowFullscreen(bool fallback) {
  std::lock_guard lock(g_window_mutex);
  return g_window_is_fullscreen ? g_window_is_fullscreen() : fallback;
}

bool SetWindowFullscreen(bool on) {
  std::function<void(bool)> set;
  {
    std::lock_guard lock(g_window_mutex);
    set = g_window_set_fullscreen;
  }
  if (!set) return false;
  set(on);
  return true;
}

bool SetCvar(std::string_view name, std::string_view label, std::string_view value) {
  if (auto result = REX_SETTINGS().SetPreference(REX_PATHS().config_file.Get(), name, value)) {
    LogChange(label, value);
    return true;
  } else {
    REXUI_WARN("[guide] {} = {}: {}", label, value, result.error().GetDescription());
  }
  return false;
}

void LogChange(std::string_view label, std::string_view value) {
  REXUI_INFO("[guide] {} = {}", label, value);
}

Item Toggle(std::string label, std::function<bool()> get, std::function<void(bool)> set,
            std::string description) {
  Item item;
  item.type = ItemType::kToggle;
  item.label = std::move(label);
  item.description = std::move(description);
  item.get_bool = std::move(get);
  item.set_bool = std::move(set);
  return item;
}

Item Choice(std::string label, std::vector<std::string> choices, std::function<int()> get,
            std::function<void(int)> set, std::string description) {
  Item item;
  item.type = ItemType::kChoice;
  item.label = std::move(label);
  item.description = std::move(description);
  item.choices = std::move(choices);
  item.get_index = std::move(get);
  item.set_index = std::move(set);
  return item;
}

Item Slider(std::string label, double min, double max, double step, std::function<double()> get,
            std::function<void(double)> set, std::string description, std::string format) {
  Item item;
  item.type = ItemType::kSlider;
  item.label = std::move(label);
  item.description = std::move(description);
  item.min = min;
  item.max = max;
  item.step = step > 0 ? step : 1.0;
  item.format = std::move(format);
  item.get_value = std::move(get);
  item.set_value = std::move(set);
  return item;
}

Item Action(std::string label, std::function<void()> run, std::string description) {
  Item item;
  item.type = ItemType::kAction;
  item.label = std::move(label);
  item.description = std::move(description);
  item.action = std::move(run);
  return item;
}

Item Info(std::string label, std::function<std::string()> text, std::string description) {
  Item item;
  item.type = ItemType::kInfo;
  item.label = std::move(label);
  item.description = std::move(description);
  item.text = std::move(text);
  return item;
}

Item CvarToggle(std::string name, std::string label, std::string description) {
  label = CvarLabel(name, std::move(label));
  Item item = Toggle(
      label, [name] { return CvarValue(name) == "true"; },
      [name, label](bool on) { SetCvar(name, label, on ? "true" : "false"); },
      CvarDescription(name, std::move(description)));
  item.cvar = name;
  item.visible = [name] { return CvarExists(name); };
  return item;
}

Item CvarChoice(std::string name, std::vector<std::string> values, std::vector<std::string> labels,
                std::string label, std::string description) {
  label = CvarLabel(name, std::move(label));
  if (labels.size() != values.size()) labels = values;
  Item item = Choice(
      label, labels,
      [name, values] {
        const std::string current = CvarValue(name);
        for (size_t i = 0; i < values.size(); ++i) {
          if (values[i] == current) return static_cast<int>(i);
        }
        return -1;
      },
      [name, values, label](int index) {
        if (index >= 0 && static_cast<size_t>(index) < values.size()) {
          SetCvar(name, label, values[static_cast<size_t>(index)]);
        }
      },
      CvarDescription(name, std::move(description)));
  item.cvar = name;
  item.visible = [name] { return CvarExists(name); };
  return item;
}

namespace {

template <typename T>
bool EqualSettingText(std::string_view lhs, std::string_view rhs) {
  T a{}, b{};
  return detail::ParseSetting(lhs, a) && detail::ParseSetting(rhs, b) && a == b;
}

bool MatchesPreset(const std::string& name, std::string_view value) {
  const auto* setting = FindSetting(name);
  if (!setting) return false;
  const auto current = setting->GetText();
  if (current == value) return true;
  switch (setting->GetType()) {
    case SettingType::kBool: return EqualSettingText<bool>(current, value);
    case SettingType::kI32:
    case SettingType::kI64: return EqualSettingText<i64>(current, value);
    case SettingType::kU32:
    case SettingType::kU64: return EqualSettingText<u64>(current, value);
    case SettingType::kF64: return EqualSettingText<f64>(current, value);
    case SettingType::kString:
      if (name.starts_with("guest.")) {
        for (const auto& var : Game().guest_variables) {
          if (std::string_view(name).substr(6) == var.name && var.type == "u8") {
            auto bool_alias = [](std::string_view text) {
              if (text == "on" || text == "true") return std::string_view("1");
              if (text == "off" || text == "false") return std::string_view("0");
              return text;
            };
            return EqualSettingText<u32>(bool_alias(current), bool_alias(value));
          }
        }
      }
      return false;
    default: return false;
  }
}

}  // namespace

Item CvarPreset(std::vector<std::string> labels,
                std::vector<std::vector<std::pair<std::string, std::string>>> bundles,
                std::string label, std::string description) {
  labels.resize(bundles.size());
  auto current = [bundles] {
    for (size_t i = 0; i < bundles.size(); ++i) {
      if (std::all_of(bundles[i].begin(), bundles[i].end(),
                      [](const auto& kv) { return MatchesPreset(kv.first, kv.second); }))
        return static_cast<int>(i);
    }
    return -1;
  };
  Item item = Choice(
      label, labels, current,
      [bundles, labels, label](int index) {
        if (index < 0 || static_cast<size_t>(index) >= bundles.size()) return;
        if (auto result = REX_SETTINGS().SetPreferences(REX_PATHS().config_file.Get(), bundles[index])) {
          LogChange(label, labels[index]);
        } else {
          REXUI_WARN("[guide] {} = {}: {}", label, labels[index], result.error().GetDescription());
        }
      },
      std::move(description));
  item.unmatched_choice = "Custom";
  item.log_choice = false;
  item.visible = [bundles] {
    return !bundles.empty() && std::all_of(bundles[0].begin(), bundles[0].end(),
                                           [](const auto& kv) { return CvarExists(kv.first); });
  };
  return item;
}

Item CvarSlider(std::string name, double min, double max, double step, std::string label,
                std::string description, std::string format) {
  label = CvarLabel(name, std::move(label));
  const bool integral = std::floor(step) == step;
  Item item = Slider(
      label, min, max, step,
      [name] {
        double v = 0;
        ParseNumber(CvarValue(name), v);
        return v;
      },
      [name, label, integral](double v) { SetCvar(name, label, FormatNumber(v, integral)); },
      CvarDescription(name, std::move(description)), std::move(format));
  item.cvar = name;
  item.visible = [name] { return CvarExists(name); };
  return item;
}

Item Cvar(std::string name, std::string label, std::string description) {
  const SettingBase* info = FindSetting(name);
  if (!info) {
    // Hidden until (unless) the setting shows up; Info keeps the type harmless.
    Item item = Info(CvarLabel(name, std::move(label)), [] { return std::string(); });
    item.cvar = name;
    item.visible = [name] { return CvarExists(name); };
    return item;
  }
  const SettingConstraints& limits = info->GetConstraints();
  if (info->GetType() == SettingType::kBool) {
    return CvarToggle(std::move(name), std::move(label), std::move(description));
  }
  if (!limits.allowed.empty()) {
    return CvarChoice(std::move(name), limits.allowed, {}, std::move(label),
                      std::move(description));
  }
  const bool numeric = info->GetType() != SettingType::kString &&
                       info->GetType() != SettingType::kPath;
  if (numeric && limits.min && limits.max) {
    const bool integral = info->GetType() != SettingType::kF64;
    return CvarSlider(std::move(name), *limits.min, *limits.max,
                      integral ? 1.0 : (*limits.max - *limits.min) / 20.0, std::move(label),
                      std::move(description), integral ? "%.0f" : "%.2f");
  }
  label = CvarLabel(name, std::move(label));
  Item item = Info(label,
                   [name] {
                     std::string value = CvarValue(name);
                     return value.empty() ? std::string("default") : value;
                   },
                   CvarDescription(name, std::move(description)));
  item.cvar = name;
  item.visible = [name] { return CvarExists(name); };
  return item;
}

void RegisterPage(Page page) {
  std::lock_guard lock(RegistryMutex());
  auto& pages = Registry();
  auto it = std::find_if(pages.begin(), pages.end(), [&](const Page& p) { return p.id == page.id; });
  if (it != pages.end()) {
    *it = std::move(page);
  } else {
    pages.push_back(std::move(page));
  }
}

void UnregisterPage(std::string_view id) {
  std::lock_guard lock(RegistryMutex());
  auto& pages = Registry();
  pages.erase(std::remove_if(pages.begin(), pages.end(), [&](const Page& p) { return p.id == id; }),
              pages.end());
}

void ClearPages() {
  std::lock_guard lock(RegistryMutex());
  Registry().clear();
}

std::vector<Page> Pages() {
  std::vector<Page> out;
  {
    std::lock_guard lock(RegistryMutex());
    out = Registry();
  }
  std::stable_sort(out.begin(), out.end(), [](const Page& a, const Page& b) {
    const int ra = BladeRank(a.blade), rb = BladeRank(b.blade);
    if (ra != rb) return ra < rb;
    if (a.blade != b.blade) return a.blade < b.blade;
    return a.order < b.order;
  });
  return out;
}

void RegisterListProvider(std::string source, ListProvider provider, ListEnterCallback on_enter) {
  if (source.empty() || !provider) return;
  std::lock_guard lock(RegistryMutex());
  ListProviders()[std::move(source)] = {std::move(provider), std::move(on_enter)};
}

bool HasListProvider(std::string_view source) {
  std::lock_guard lock(RegistryMutex());
  return ListProviders().contains(std::string(source));
}

void UnregisterListProvider(std::string_view source) {
  std::lock_guard lock(RegistryMutex());
  ListProviders().erase(std::string(source));
}

void ClearListProviders() {
  std::lock_guard lock(RegistryMutex());
  ListProviders().clear();
}

void EnterList(std::string_view source) {
  ListEnterCallback on_enter;
  {
    std::lock_guard lock(RegistryMutex());
    auto it = ListProviders().find(std::string(source));
    if (it == ListProviders().end()) return;
    on_enter = it->second.on_enter;
  }
  if (on_enter) on_enter();
}

std::vector<Item> BuildList(std::string_view source) {
  ListProvider provider;
  {
    std::lock_guard lock(RegistryMutex());
    auto it = ListProviders().find(std::string(source));
    if (it == ListProviders().end()) return {};
    provider = it->second.build;
  }
  return provider();
}

}  // namespace rex::ui::guide
