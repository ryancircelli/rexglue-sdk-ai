/**
 * @file        base/settings/settings_registry.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <optional>
#include <set>

#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/console_command.h>
#include <rex/platform/process.h>

#include "base/settings/settings_internal.h"

namespace rex {

namespace {

constexpr std::string_view kCvarEnvPrefix = "REX_CVAR_";

std::string ToUpperEnv(std::string_view name) {
  std::string out = "REX_";
  for (char c : name) {
    out += (c == '.') ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string ToCvarSingleUnderscoreEnv(std::string_view name) {
  std::string out(kCvarEnvPrefix);
  for (char c : name) {
    out += (c == '.') ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string ToCvarDoubleUnderscoreEnv(std::string_view name) {
  std::string out(kCvarEnvPrefix);
  for (char c : name) {
    if (c == '.') {
      out += "__";
    } else {
      out += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
  }
  return out;
}

struct EnvMatch {
  std::string value;
  std::string key;
  bool is_cvar = false;
};

std::optional<EnvMatch> EnvLookupForName(std::string_view name) {
  const std::string cvar_double = ToCvarDoubleUnderscoreEnv(name);
  if (auto env = platform::GetEnvironmentValue(cvar_double)) {
    return EnvMatch{std::move(*env), cvar_double, true};
  }
  const std::string cvar_single = ToCvarSingleUnderscoreEnv(name);
  if (auto env = platform::GetEnvironmentValue(cvar_single)) {
    return EnvMatch{std::move(*env), cvar_single, true};
  }
  const std::string legacy = ToUpperEnv(name);
  if (auto env = platform::GetEnvironmentValue(legacy)) {
    return EnvMatch{std::move(*env), legacy, false};
  }
  return std::nullopt;
}

// REX_CVAR_* (double-underscore then single-underscore) wins over REX_*; canonical name wins over aliases.
std::optional<EnvMatch> EnvText(const std::map<std::string, std::string, std::less<>>& aliases,
                                const std::string& name) {
  if (auto match = EnvLookupForName(name)) {
    return match;
  }
  for (const auto& [old_name, new_name] : aliases) {
    if (new_name == name) {
      if (auto match = EnvLookupForName(old_name)) {
        return match;
      }
    }
  }
  return std::nullopt;
}

constexpr std::string_view LayerLabel(SettingLayer layer) noexcept {
  switch (layer) {
    case SettingLayer::kDefault:
      return "default";
    case SettingLayer::kTitle:
      return "title";
    case SettingLayer::kFile:
      return "file";
    case SettingLayer::kEnvironment:
      return "env";
    case SettingLayer::kCommandLine:
      return "cli";
    case SettingLayer::kRuntime:
      return "runtime";
    case SettingLayer::kLock:
      return "lock";
  }
  return "unknown";
}

}  // namespace

SettingsRegistry::SettingsRegistry() : state_(std::make_unique<State>()) {
  RegisterAliases(*this);
}

SettingsRegistry::~SettingsRegistry() = default;

SettingsRegistry& GetSettingsRegistry() {
  static SettingsRegistry* settings = new SettingsRegistry();
  return *settings;
}

Result<void> SettingsRegistry::Register(SettingOwner& owner) {
  std::lock_guard lock(state_->mutex);
  for (SettingBase* setting : owner.state_->settings) {
    if (auto alias = state_->aliases.find(setting->GetName()); alias != state_->aliases.end()) {
      return Err(
          ErrorCategory::kConfig,
          alias->second.empty()
              ? std::format("{} cannot be registered, it is a removed name", setting->GetName())
              : std::format("{} cannot be registered, it is an alias of {}", setting->GetName(),
                            alias->second));
    }
    if (auto it = state_->settings.find(setting->GetName()); it != state_->settings.end()) {
      return Err(ErrorCategory::kConfig,
                 std::format("{} is registered by '{}' and '{}'", setting->GetName(),
                             it->second->GetOwner().GetScope(), owner.GetScope()));
    }
  }
  for (ConsoleCommand* command : owner.state_->commands) {
    if (state_->commands.contains(command->GetName())) {
      return Err(ErrorCategory::kConfig, std::format("{} is registered twice", command->GetName()));
    }
  }
  for (SettingBase* setting : owner.state_->settings) {
    if (setting->state_->session_generation.has_value() &&
        *setting->state_->session_generation != state_->session_generation) {
      // Static SettingOwners unregistered before EndSession() still hold values/layers from
      // the previous run; reset them to defaults before replaying this session's layers.
      if (setting->Store(setting->RenderDefault())) {
        setting->state_->layer = SettingLayer::kDefault;
        setting->state_->restart_pending = false;
        setting->state_->title_default.reset();
        setting->state_->text_before_runtime.reset();
        setting->state_->launch_override.reset();
        setting->Publish();
      }
    }
    setting->state_->session_generation = state_->session_generation;
    state_->settings.emplace(setting->GetName(), setting);
  }
  for (ConsoleCommand* command : owner.state_->commands) {
    state_->commands.emplace(command->GetName(), command);
  }
  owner.state_->registered = true;

  for (SettingBase* setting : owner.state_->settings) {
    const std::string& name = setting->GetName();
    // A value set under an old name before its alias existed waits under that old name.
    for (const auto& [old_name, new_name] : state_->aliases) {
      if (new_name != name) continue;
      auto old = state_->waiting.find(old_name);
      if (old == state_->waiting.end()) continue;
      auto& merged = state_->waiting[name];
      for (size_t i = 0; i < kSettingLayerCount; ++i) {
        if (old->second[i] && !merged[i]) merged[i] = old->second[i];
      }
      state_->waiting.erase(old);
      state_->awaiting.erase(old_name);
      state_->awaiting.insert(name);
    }
    if (auto waiting = state_->waiting.find(name); waiting != state_->waiting.end()) {
      auto layers = waiting->second;
      state_->waiting.erase(waiting);
      state_->awaiting.erase(name);
      for (size_t i = 0; i < kSettingLayerCount; ++i) {
        const auto& layer = layers[i];
        if (!layer)
          continue;
        if (auto r = SetRegisteredText(*setting, static_cast<SettingLayer>(i), *layer); !r) {
          state_->notices.push_back(r.error().GetDescription());
        }
      }
    }
    if (!state_->env_active)
      continue;
    if (auto env = EnvText(state_->aliases, name)) {
      if (auto r = SetRegisteredText(*setting, SettingLayer::kEnvironment, env->value); !r) {
        state_->notices.push_back(r.error().GetDescription());
      } else if (env->is_cvar) {
        state_->cvar_env_sources[name] = env->key;
      }
    }
  }
  return Ok();
}

void SettingsRegistry::Detach(SettingBase& setting) {
  std::lock_guard lock(state_->mutex);
  state_->settings.erase(setting.GetName());
}

void SettingsRegistry::Detach(ConsoleCommand& command) {
  std::lock_guard lock(state_->mutex);
  state_->commands.erase(command.GetName());
}

void SettingsRegistry::ApplyEnvironment() {
  std::lock_guard lock(state_->mutex);
  state_->env_active = true;
  for (auto& [name, setting] : state_->settings) {
    if (auto env = EnvText(state_->aliases, name)) {
      if (auto r = SetRegisteredText(*setting, SettingLayer::kEnvironment, env->value); !r) {
        state_->notices.push_back(r.error().GetDescription());
      } else if (env->is_cvar) {
        state_->cvar_env_sources[name] = env->key;
      }
    }
  }
}

void SettingsRegistry::Unregister(SettingOwner& owner) {
  std::lock_guard lock(state_->mutex);
  for (SettingBase* setting : owner.state_->settings) {
    const auto remember = [&](SettingLayer layer, const std::string& text) {
      state_->waiting[setting->GetName()][static_cast<size_t>(layer)] = text;
    };
    if (setting->state_->title_default)
      remember(SettingLayer::kTitle, *setting->state_->title_default);
    if (setting->state_->launch_override) {
      const auto& [layer, text] = *setting->state_->launch_override;
      remember(layer, text);
    }
    if (setting->GetLayer() != SettingLayer::kDefault &&
        setting->GetLayer() != SettingLayer::kLock) {
      remember(setting->GetLayer(), setting->GetText());
    }
    state_->settings.erase(setting->GetName());
  }
  for (ConsoleCommand* command : owner.state_->commands) {
    state_->commands.erase(command->GetName());
  }
  owner.state_->registered = false;
}

Result<SettingBase*> SettingsRegistry::Find(std::string_view name) const {
  std::lock_guard lock(state_->mutex);
  if (auto it = state_->settings.find(name); it != state_->settings.end()) {
    return it->second;
  }
  return Err<SettingBase*>(ErrorCategory::kNotFound, std::format("no setting named {}", name));
}

std::vector<SettingBase*> SettingsRegistry::Enumerate(std::string_view scope) const {
  std::lock_guard lock(state_->mutex);
  std::vector<SettingBase*> out;
  const std::string prefix = scope.empty() ? std::string() : std::string(scope) + ".";
  for (auto& [name, setting] : state_->settings) {
    if (prefix.empty() || name.starts_with(prefix))
      out.push_back(setting);
  }
  return out;
}

std::vector<ConsoleCommand*> SettingsRegistry::EnumerateCommands(std::string_view scope) const {
  std::lock_guard lock(state_->mutex);
  std::vector<ConsoleCommand*> out;
  const std::string prefix = scope.empty() ? std::string() : std::string(scope) + ".";
  for (auto& [name, command] : state_->commands) {
    if (prefix.empty() || name.starts_with(prefix))
      out.push_back(command);
  }
  return out;
}

bool SettingsRegistry::ApplyOldLogFile(SettingLayer layer, std::string_view name,
                                       std::string_view text, Result<void>& result) {
  bool flag = false;
  if (name != "log.file" || detail::ParseSetting(text, flag)) {
    return false;
  }
  result = Ok();
  if (text.empty()) {
    return true;
  }
  {
    std::lock_guard lock(state_->mutex);
    state_->notices.push_back(
        std::format("log.file {} is now log.file, app.log_root and log.file_name", text));
  }
  const std::filesystem::path path{std::string(text)};
  result = SetText(layer, "log.file", "true");
  if (result && path.has_parent_path()) {
    result = SetText(layer, "app.log_root", path.parent_path().string());
  }
  if (result) {
    result = SetText(layer, "log.file_name", path.filename().string());
  }
  return true;
}

Result<void> SettingsRegistry::SetRegisteredText(SettingBase& setting, SettingLayer layer,
                                                 std::string_view text) {
  if (layer >= setting.GetLayer())
    return setting.SetText(layer, text);

  // A manifest can arrive after a file or launch value has already taken precedence.
  if (layer == SettingLayer::kTitle && setting.Check(text))
    setting.state_->title_default = text;
  // Environment processing can follow registration of a waiting command-line value.
  if ((layer == SettingLayer::kEnvironment || layer == SettingLayer::kCommandLine) &&
      !setting.state_->launch_override && setting.Check(text)) {
    setting.state_->launch_override.emplace(layer, text);
  }
  return Ok();
}

Result<void> SettingsRegistry::SetText(SettingLayer layer, std::string_view name,
                                       std::string_view text) {
  if (Result<void> converted = Ok(); ApplyOldLogFile(layer, name, text, converted)) {
    return converted;
  }
  std::lock_guard lock(state_->mutex);
  std::string resolved(name);
  if (auto alias = state_->aliases.find(name); alias != state_->aliases.end()) {
    if (alias->second.empty()) {
      state_->notices.push_back(std::format("{} was removed and is ignored", name));
      return Ok();
    }
    resolved = alias->second;
    state_->notices.push_back(std::format("{} is now {}", name, resolved));
  }
  if (auto it = state_->settings.find(resolved); it != state_->settings.end()) {
    return SetRegisteredText(*it->second, layer, text);
  }
  state_->waiting[resolved][static_cast<size_t>(layer)] = std::string(text);
  state_->awaiting.insert(resolved);
  return Ok();
}

Result<void> SettingsRegistry::SetText(std::string_view name, std::string_view text) {
  if (Result<void> converted = Ok();
      ApplyOldLogFile(SettingLayer::kRuntime, name, text, converted)) {
    return converted;
  }
  std::lock_guard lock(state_->mutex);
  std::string resolved(name);
  if (auto alias = state_->aliases.find(name); alias != state_->aliases.end()) {
    if (alias->second.empty()) {
      state_->notices.push_back(std::format("{} was removed and is ignored", name));
      return Ok();
    }
    resolved = alias->second;
    state_->notices.push_back(std::format("{} is now {}", name, resolved));
  }
  auto found = Find(resolved);
  if (!found) {
    return std::unexpected(found.error());
  }
  return (*found)->SetText(SettingLayer::kRuntime, text);
}

void SettingsRegistry::AddAlias(std::string_view old_name, std::string_view new_name) {
  std::lock_guard lock(state_->mutex);
  state_->aliases[std::string(old_name)] = std::string(new_name);
  // A value set under the old name before the alias existed (a plugin's flat metal_x / gpu_x from a
  // manifest, config file or args.txt) moves to the new name instead of waiting there for ever.
  auto waiting = state_->waiting.find(old_name);
  if (waiting == state_->waiting.end())
    return;
  auto layers = std::move(waiting->second);
  state_->waiting.erase(waiting);
  if (auto it = state_->awaiting.find(old_name); it != state_->awaiting.end())
    state_->awaiting.erase(it);
  if (new_name.empty()) {
    state_->notices.push_back(std::format("{} was removed and is ignored", old_name));
    return;
  }
  state_->notices.push_back(std::format("{} is now {}", old_name, new_name));
  const auto canonical = state_->waiting.find(new_name);
  for (size_t i = 0; i < kSettingLayerCount; ++i) {
    // The new name set at the same layer wins over the old one.
    if (!layers[i] || (canonical != state_->waiting.end() && canonical->second[i]))
      continue;
    if (auto r = SetText(static_cast<SettingLayer>(i), new_name, *layers[i]); !r)
      state_->notices.push_back(r.error().GetDescription());
  }
}

bool SettingsRegistry::IsAlias(std::string_view name) const {
  std::lock_guard lock(state_->mutex);
  return state_->aliases.contains(name);
}

std::string SettingsRegistry::ResolveAlias(std::string_view name) const {
  std::lock_guard lock(state_->mutex);
  if (auto alias = state_->aliases.find(name); alias != state_->aliases.end()) {
    return alias->second;
  }
  return std::string(name);
}

void SettingsRegistry::EndSession() {
  std::lock_guard lock(state_->mutex);
  ++state_->session_generation;
  for (auto& [name, setting] : state_->settings) {
    if (setting->Store(setting->RenderDefault())) {
      setting->state_->layer = SettingLayer::kDefault;
      setting->state_->restart_pending = false;
      setting->state_->title_default.reset();
      setting->state_->text_before_runtime.reset();
      setting->state_->launch_override.reset();
      setting->Publish();
      setting->Notify();
    }
    setting->state_->session_generation = state_->session_generation;
  }
  state_->waiting.clear();
  state_->awaiting.clear();
  state_->notices.clear();
  state_->config_baselines.clear();
  state_->cvar_env_sources.clear();
  state_->env_active = false;
  g_startup_frozen = false;
  g_launch_frozen = false;
}

std::vector<std::string> SettingsRegistry::TakeNotices() {
  std::lock_guard lock(state_->mutex);
  return std::exchange(state_->notices, {});
}

std::vector<UnknownSetting> SettingsRegistry::TakeUnknown() {
  std::lock_guard lock(state_->mutex);
  std::vector<UnknownSetting> out;
  for (const std::string& name : std::exchange(state_->awaiting, {})) {
    const auto waiting = state_->waiting.find(name);
    if (waiting == state_->waiting.end()) {
      continue;
    }
    for (size_t i = kSettingLayerCount; i > 0; --i) {
      if (waiting->second[i - 1]) {
        out.push_back({name, static_cast<SettingLayer>(i - 1)});
        break;
      }
    }
  }
  // A REX_<SCOPE>_... variable of a registered scope that names no setting or old name (a typo, a
  // renamed setting) is dropped silently by the environment layer, so it is unknown too.
  std::set<std::string, std::less<>> known;
  std::vector<std::string> scopes;
  for (const auto& [name, setting] : state_->settings) {
    known.insert(ToUpperEnv(name));
    known.insert(ToCvarSingleUnderscoreEnv(name));
    known.insert(ToCvarDoubleUnderscoreEnv(name));
    if (const size_t dot = name.rfind('.'); dot != std::string::npos)
      scopes.push_back(ToUpperEnv(name.substr(0, dot)) + "_");
  }
  for (const auto& [old_name, new_name] : state_->aliases) {
    known.insert(ToUpperEnv(old_name));
    known.insert(ToCvarSingleUnderscoreEnv(old_name));
    known.insert(ToCvarDoubleUnderscoreEnv(old_name));
  }
  for (const auto& [key, value] : platform::EnumerateEnvironment()) {
    // REX_GPU_TRACE_*: read directly by the GPU trace trigger, not settings.
    if (known.contains(key) || key.starts_with("REX_GPU_TRACE_"))
      continue;
    if (key.starts_with(kCvarEnvPrefix) ||
        std::ranges::any_of(scopes, [&](const std::string& s) { return key.starts_with(s); })) {
      out.push_back({key, SettingLayer::kEnvironment});
    }
  }
  return out;
}

Result<void> SettingsRegistry::Reset(std::string_view name) {
  auto found = Find(name);
  if (!found) {
    return std::unexpected(found.error());
  }
  return (*found)->Reset();
}

Result<void> SettingsRegistry::Run(std::string_view name, std::string_view args) {
  ConsoleCommand* command = nullptr;
  {
    std::lock_guard lock(state_->mutex);
    if (auto it = state_->commands.find(name); it != state_->commands.end())
      command = it->second;
  }
  if (!command) {
    return Err(ErrorCategory::kNotFound, std::format("no command named {}", name));
  }
  return command->Run(args);
}

std::vector<std::string> SettingsRegistry::GetRestartPending() const {
  std::lock_guard lock(state_->mutex);
  std::vector<std::string> out;
  for (auto& [name, setting] : state_->settings) {
    if (setting->IsRestartPending())
      out.push_back(name);
  }
  return out;
}

std::optional<std::string> SettingsRegistry::ParseCvarEnvName(std::string_view env_key) {
  if (!env_key.starts_with(kCvarEnvPrefix)) {
    return std::nullopt;
  }
  const std::string_view suffix = env_key.substr(kCvarEnvPrefix.size());
  if (suffix.empty()) {
    return std::nullopt;
  }
  std::string out;
  out.reserve(suffix.size());
  if (suffix.find("__") != std::string_view::npos) {
    size_t pos = 0;
    while (pos <= suffix.size()) {
      const size_t next = suffix.find("__", pos);
      const std::string_view seg =
          next == std::string_view::npos ? suffix.substr(pos) : suffix.substr(pos, next - pos);
      if (seg.empty() || seg.front() == '_' || seg.back() == '_') {
        return std::nullopt;
      }
      if (!out.empty()) {
        out += '.';
      }
      for (char c : seg) {
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (next == std::string_view::npos) {
        break;
      }
      pos = next + 2;
    }
    return out;
  }
  if (suffix.front() == '_' || suffix.back() == '_') {
    return std::nullopt;
  }
  bool replaced_first_underscore = false;
  for (char c : suffix) {
    if (c == '_' && !replaced_first_underscore) {
      out += '.';
      replaced_first_underscore = true;
    } else {
      out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
  }
  return out;
}

std::string SettingsRegistry::EffectiveConfigSummary() const {
  std::lock_guard lock(state_->mutex);
  std::vector<std::string> lines;
  size_t cvar_count = 0;
  for (const auto& [name, setting] : state_->settings) {
    const SettingLayer layer = setting->GetLayer();
    const std::string value = setting->GetText();
    const std::string def = setting->GetDefaultText();
    if (layer == SettingLayer::kDefault && value == def) {
      continue;
    }
    std::string cvar_note;
    if (layer == SettingLayer::kEnvironment) {
      if (auto it = state_->cvar_env_sources.find(name); it != state_->cvar_env_sources.end()) {
        cvar_note = std::format(" via {}", it->second);
        ++cvar_count;
      }
    }
    lines.push_back(std::format("  {} = {} (default: {}, source: {}{})", name, value, def,
                                LayerLabel(layer), cvar_note));
  }
  if (lines.empty()) {
    return "Effective config: all settings at defaults (0 overrides)";
  }
  std::string summary = std::format("Effective config: {} non-default setting(s), {} REX_CVAR_* override(s)",
                                    lines.size(), cvar_count);
  for (const std::string& line : lines) {
    summary += '\n';
    summary += line;
  }
  return summary;
}

}  // namespace rex
