// SPDX-License-Identifier: 0BSD
/**
 * @file        game_manifest.cpp
 * @brief       Title manifest reader (rex/game_info.h).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/game_info.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <limits>

#include <toml++/toml.hpp>

namespace rex {
namespace {

bool Fail(std::string* error, std::string message) {
  if (error) *error = std::move(message);
  return false;
}

bool ReadString(const toml::table& table, const char* key, std::string& out, std::string* error) {
  const toml::node* node = table.get(key);
  if (!node) return true;
  if (const auto* value = node->as_string()) {
    out = value->get();
    return true;
  }
  return Fail(error, std::string("game.") + key + " must be a string");
}

// Whether `name` is a setting or the old name of one.
bool IsKnownSetting(SettingsRegistry& settings, std::string_view name) {
  return settings.IsAlias(name) || static_cast<bool>(settings.Find(name));
}

}  // namespace

// A TOML scalar as setting text.
static bool ScalarText(const toml::node& node, std::string& out) {
  if (const auto* s = node.as_string()) {
    out = s->get();
  } else if (const auto* b = node.as_boolean()) {
    out = b->get() ? "true" : "false";
  } else if (const auto* i = node.as_integer()) {
    out = std::to_string(i->get());
  } else if (const auto* f = node.as_floating_point()) {
    out = std::to_string(f->get());
  } else {
    return false;
  }
  return true;
}

// Settings a renderer profile may name: the GPU backends' own.
static bool IsRendererSetting(std::string_view name) {
  for (std::string_view prefix :
       {"metal_", "vulkan_", "d3d12_", "gpu_", "draw_resolution_scale_", "gpu.", "xenos."}) {
    if (name.starts_with(prefix)) return true;
  }
  return name == "half_pixel_offset" || name == "anisotropic_override";
}

bool LoadGameManifest(std::string_view toml_text, GameInfo& info, std::string* error) {
  toml::table root;
  try {
    root = toml::parse(toml_text);
  } catch (const toml::parse_error& err) {
    return Fail(error, std::string(err.description()));
  }

  GameInfo next = info;
  if (const toml::table* game = root["game"].as_table()) {
    if (!ReadString(*game, "name", next.short_name, error) ||
        !ReadString(*game, "executable", next.executable, error) ||
        !ReadString(*game, "data_root", next.data_root, error) ||
        !ReadString(*game, "local_data_root", next.local_data_root, error) ||
        !ReadString(*game, "shader_pack", next.shader_pack, error) ||
        !ReadString(*game, "pipeline_list", next.pipeline_list, error)) {
      return false;
    }
    if (const toml::node* ids = game->get("title_ids")) {
      const toml::array* list = ids->as_array();
      if (!list) return Fail(error, "game.title_ids must be an array of hex strings");
      next.title_ids.clear();
      for (const toml::node& id : *list) {
        const auto* text = id.as_string();
        uint32_t value = 0;
        const std::string& s = text ? text->get() : std::string();
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value, 16);
        if (!text || s.empty() || ec != std::errc() || end != s.data() + s.size()) {
          return Fail(error, "game.title_ids entries must be hex strings such as \"415608C3\"");
        }
        next.title_ids.push_back(value);
      }
    }
    if (const toml::node* port = game->get("first_link_port")) {
      const auto* value = port->as_integer();
      if (!value || value->get() < 1 || value->get() > std::numeric_limits<uint16_t>::max() - 2) {
        return Fail(error, "game.first_link_port must be a port number");
      }
      next.first_link_port = uint16_t(value->get());
    }
  }

  if (const toml::node* defaults_node = root.get("defaults")) {
    const toml::table* defaults = defaults_node->as_table();
    if (!defaults) return Fail(error, "defaults must be a table");
    next.default_cvars.clear();
    for (const auto& [key, node] : *defaults) {
      std::string value;
      if (!ScalarText(node, value)) {
        return Fail(error, "defaults." + std::string(key.str()) + " must be a string, boolean or number");
      }
      next.default_cvars.emplace_back(std::string(key.str()), std::move(value));
    }
  }

  if (const toml::node* modules_node = root.get("launch_modules")) {
    const toml::array* modules = modules_node->as_array();
    if (!modules) return Fail(error, "launch_modules must be an array of tables ([[launch_modules]])");
    next.launch_modules.clear();
    for (const toml::node& node : *modules) {
      const toml::table* table = node.as_table();
      const auto* file = table ? table->get_as<std::string>("file") : nullptr;
      const auto* binary = table ? table->get_as<std::string>("binary") : nullptr;
      if (!file || !binary || file->get().empty() || binary->get().empty()) {
        return Fail(error, "each [[launch_modules]] entry needs file and binary strings");
      }
      next.launch_modules.emplace_back(file->get(), binary->get());
    }
  }

  if (const toml::node* renderer_node = root.get("renderer")) {
    const toml::table* renderer = renderer_node->as_table();
    if (!renderer) return Fail(error, "renderer must be a table");
    if (const toml::node* quirks_node = renderer->get("quirks")) {
      const toml::array* quirks = quirks_node->as_array();
      if (!quirks) return Fail(error, "renderer.quirks must be an array of names");
      next.renderer.quirks.clear();
      for (const toml::node& quirk : *quirks) {
        const auto* name = quirk.as_string();
        if (!name || name->get().empty() || name->get().find(',') != std::string::npos) {
          return Fail(error, "renderer.quirks entries must be names such as \"fable2\"");
        }
        next.renderer.quirks.push_back(name->get());
      }
    }
    if (const toml::node* settings_node = renderer->get("settings")) {
      const toml::table* settings = settings_node->as_table();
      if (!settings) return Fail(error, "renderer.settings must be a table");
      next.renderer.settings.clear();
      for (const auto& [key, node] : *settings) {
        std::string name(key.str());
        if (!IsRendererSetting(name)) {
          return Fail(error, "renderer.settings." + name + " is not a GPU backend setting");
        }
        std::string value;
        if (!ScalarText(node, value)) {
          return Fail(error, "renderer.settings." + name + " must be a string, boolean or number");
        }
        next.renderer.settings.emplace_back(std::move(name), std::move(value));
      }
    }
  }

  if (const toml::node* guide_node = root.get("guide")) {
    const toml::table* guide = guide_node->as_table();
    if (!guide) return Fail(error, "guide must be a table");
    if (const toml::node* pages_node = guide->get("pages")) {
      const toml::array* pages = pages_node->as_array();
      if (!pages) return Fail(error, "guide.pages must be an array of tables");
      next.guide_pages.clear();
      for (size_t pi = 0; pi < pages->size(); ++pi) {
        const toml::table* page = (*pages)[pi].as_table();
        const auto* title = page ? page->get_as<std::string>("title") : nullptr;
        const auto* description = page ? page->get_as<std::string>("description") : nullptr;
        if (!title || title->get().empty())
          return Fail(error, "each guide.pages entry needs a title string");
        GuidePageInfo page_info;
        page_info.title = title->get();
        if (description) page_info.description = description->get();
        if (const auto* type = page->get_as<std::string>("type")) page_info.type = type->get();
        if (const auto* source = page->get_as<std::string>("source")) page_info.source = source->get();
        if (page_info.type != "settings" && page_info.type != "list")
          return Fail(error, "guide page type must be settings or list");
        if (page_info.type == "list" && page_info.source.empty())
          return Fail(error, "list guide pages need a source string");
        if (const toml::node* settings_node = page->get("settings")) {
          if (page_info.type != "settings") return Fail(error, "list guide pages cannot declare settings");
          const toml::array* settings = settings_node->as_array();
          if (!settings) return Fail(error, "guide.pages.settings must be an array of tables");
          for (const toml::node& setting_node : *settings) {
            const toml::table* setting = setting_node.as_table();
            const auto* label = setting ? setting->get_as<std::string>("label") : nullptr;
            const auto* cvar = setting ? setting->get_as<std::string>("cvar") : nullptr;
            const auto* command = setting ? setting->get_as<std::string>("command") : nullptr;
            const auto* type = setting ? setting->get_as<std::string>("type") : nullptr;
            const auto* row_description = setting ? setting->get_as<std::string>("description") : nullptr;
            const bool preset = type && type->get() == "preset";
            const bool action = type && type->get() == "action";
            if (!label || label->get().empty() || !type)
              return Fail(error, "each guide setting needs label and type strings");
            if (action && (!command || command->get().empty()))
              return Fail(error, "action guide settings need a non-empty command string");
            if (!preset && !action && (!cvar || cvar->get().empty()))
              return Fail(error, "each guide setting needs label, cvar and type strings");
            GuideSetting row{label->get(), cvar ? cvar->get() : std::string(), type->get(), {}, {},
                             row_description ? row_description->get() : std::string(), {},
                             command ? command->get() : std::string()};
            if (preset) {
              const toml::array* labels = setting->get_as<toml::array>("labels");
              const toml::array* bundles = setting->get_as<toml::array>("presets");
              if (!labels || !bundles || labels->empty() || labels->size() != bundles->size())
                return Fail(error, "preset guide settings need labels and one presets table per label");
              for (size_t bi = 0; bi < bundles->size(); ++bi) {
                const auto* shown = (*labels)[bi].as_string();
                const toml::table* bundle = (*bundles)[bi].as_table();
                if (!shown || shown->get().empty() || !bundle || bundle->empty())
                  return Fail(error, "preset labels must be strings and each preset a non-empty table");
                row.labels.push_back(shown->get());
                std::vector<std::pair<std::string, std::string>> values;
                for (const auto& [key, value] : *bundle) {
                  const auto* text = value.as_string();
                  if (!text) return Fail(error, "preset values must be strings");
                  values.emplace_back(std::string(key.str()), text->get());
                }
                std::sort(values.begin(), values.end());
                if (!row.presets.empty()) {
                  const auto& first = row.presets.front();
                  if (values.size() != first.size() ||
                      !std::equal(values.begin(), values.end(), first.begin(),
                                  [](const auto& a, const auto& b) { return a.first == b.first; }))
                    return Fail(error, "every preset must name the same settings");
                }
                row.presets.push_back(std::move(values));
              }
            } else if (row.type == "choice") {
              const toml::array* choices = setting->get_as<toml::array>("choices");
              if (!choices || choices->empty())
                return Fail(error, "choice guide settings need a non-empty choices array");
              for (const toml::node& choice : *choices) {
                const auto* value = choice.as_string();
                if (!value || value->get().empty())
                  return Fail(error, "guide choices must be non-empty strings");
                row.choices.push_back(value->get());
              }
              if (const toml::array* labels = setting->get_as<toml::array>("labels")) {
                for (const toml::node& shown : *labels) {
                  const auto* value = shown.as_string();
                  if (!value || value->get().empty())
                    return Fail(error, "guide labels must be non-empty strings");
                  row.labels.push_back(value->get());
                }
                if (row.labels.size() != row.choices.size())
                  return Fail(error, "guide labels need one entry per choice");
              }
            } else if (row.type != "toggle" && row.type != "action") {
              return Fail(error, "guide setting type must be toggle, choice, preset or action");
            }
            page_info.settings.push_back(std::move(row));
          }
        }
        next.guide_pages.push_back(std::move(page_info));
      }
    }
  }

  if (const toml::node* guest_node = root.get("guest")) {
    const toml::table* guest = guest_node->as_table();
    const toml::array* vars = guest ? guest->get_as<toml::array>("variables") : nullptr;
    if (!guest || (guest->get("variables") && !vars))
      return Fail(error, "guest.variables must be an array of tables");
    next.guest_variables.clear();
    for (size_t vi = 0; vars && vi < vars->size(); ++vi) {
      const toml::node& var_node = (*vars)[vi];
      const toml::table* var = var_node.as_table();
      const auto* name = var ? var->get_as<std::string>("name") : nullptr;
      const auto* type = var ? var->get_as<std::string>("type") : nullptr;
      const auto* address = var ? var->get_as<int64_t>("address") : nullptr;
      if (!name || name->get().empty() || !type || !address)
        return Fail(error, "each guest variable needs name, type and address");
      GuestVariableInfo info_var;
      info_var.name = name->get();
      info_var.type = type->get();
      info_var.address = static_cast<uint32_t>(address->get());
      if (info_var.type != "f32" && info_var.type != "i32" && info_var.type != "u32" && info_var.type != "u8")
        return Fail(error, "guest variable type must be f32, i32, u32 or u8");
      if (const auto* pointer = var->get_as<int64_t>("pointer")) info_var.pointer = static_cast<uint32_t>(pointer->get());
      if (const auto* hash = var->get_as<std::string>("module_hash")) {
        info_var.module_hash = std::strtoull(hash->get().c_str(), nullptr, 16);
        if (!info_var.module_hash) return Fail(error, "guest variable module_hash must be hex digits");
      }
      if (const auto* description = var->get_as<std::string>("description")) info_var.description = description->get();
      next.guest_variables.push_back(std::move(info_var));
    }
  }

  info = std::move(next);
  return true;
}

std::string_view CanonicalDefaultName(std::string_view key) {
  if (key == "offline_user_count") return "local_profile_count";
  return key;
}

int ApplyGameDefaults(const GameInfo& info, SettingsRegistry& settings) {
  int applied = 0;
  for (const auto& [key, value] : info.default_cvars) {
    const std::string_view name = CanonicalDefaultName(key);
    const bool known = IsKnownSetting(settings, name);
    // A setting registered later (a GPU plugin's) takes the waiting value when it registers.
    if (settings.SetText(SettingLayer::kTitle, name, value) && known) {
      ++applied;
    }
  }
  return applied;
}

int ApplyGameDefaults(const GameInfo& info) {
  return ApplyGameDefaults(info, REX_SETTINGS());
}

std::vector<std::string> UnknownGameDefaults(const GameInfo& info, SettingsRegistry& settings) {
  std::vector<std::string> unknown;
  for (const auto& [key, value] : info.default_cvars) {
    if (!IsKnownSetting(settings, CanonicalDefaultName(key))) unknown.push_back(key);
  }
  return unknown;
}

bool ApplyRendererProfile(const RendererProfile& profile, SettingsRegistry& settings) {
  bool ok = true;
  if (!profile.quirks.empty()) {
    std::string quirks;
    for (const auto& quirk : profile.quirks) {
      quirks += (quirks.empty() ? "" : ",") + quirk;
    }
    ok = static_cast<bool>(settings.SetText(SettingLayer::kTitle, "metal_title_quirks", quirks)) && ok;
  }
  for (const auto& [name, value] : profile.settings) {
    // A flat metal_x option is the plugin's gpu.metal.x setting; name it so it waits under the
    // right name until the plugin registers.
    const std::string full =
        name.starts_with("metal_") && name != "metal_title_quirks" ? "gpu.metal." + name.substr(6)
                                                                    : name;
    ok = static_cast<bool>(settings.SetText(SettingLayer::kTitle, full, value)) && ok;
  }
  return ok;
}

bool ApplyRendererProfile(const RendererProfile& profile) {
  return ApplyRendererProfile(profile, REX_SETTINGS());
}

}  // namespace rex
