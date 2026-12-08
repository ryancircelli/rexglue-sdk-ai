#include <format>
#include <limits>
#include <ranges>
#include <sstream>

#include <toml++/toml.hpp>

#include <rex/platform/file.h>

#include "base/settings/settings_internal.h"

namespace rex {

namespace {

toml::table& TableFor(toml::table& root, std::string_view dotted_scope) {
  toml::table* table = &root;
  size_t start = 0;
  while (start <= dotted_scope.size()) {
    size_t dot = dotted_scope.find('.', start);
    std::string part(dotted_scope.substr(start, dot == std::string_view::npos ? dot : dot - start));
    auto* child = table->get_as<toml::table>(part);
    if (!child) {
      table->insert_or_assign(part, toml::table());
      child = table->get_as<toml::table>(part);
    }
    table = child;
    if (dot == std::string_view::npos)
      break;
    start = dot + 1;
  }
  return *table;
}

std::string KeyPath(std::string_view scope, std::string_view key) {
  return scope.empty() ? std::string(key) : std::format("{}.{}", scope, key);
}

bool EraseSettings(toml::table& table, std::string_view scope,
                   const std::set<std::string, std::less<>>& names) {
  bool changed = false;
  for (auto it = table.begin(); it != table.end();) {
    auto&& [key, node] = *it;
    const std::string name = KeyPath(scope, key.str());
    if (auto* child = node.as_table()) {
      if (EraseSettings(*child, name, names)) {
        changed = true;
        if (child->empty()) {
          it = table.erase(it);
          continue;
        }
      }
    } else if (names.contains(name)) {
      it = table.erase(it);
      changed = true;
      continue;
    }
    ++it;
  }
  return changed;
}

Result<std::string> ReadConfig(const std::filesystem::path& file) {
  std::error_code ec;
  const auto type = std::filesystem::symlink_status(file, ec).type();
  if (type == std::filesystem::file_type::not_found)
    return std::string();
  if (ec || !std::filesystem::is_regular_file(file, ec)) {
    return Err<std::string>(ErrorCategory::kIO, std::format("cannot read {}", file.string()));
  }
  auto data = platform::ReadHostFile(file);
  if (!data)
    return std::unexpected(data.error());
  return std::string(data->begin(), data->end());
}

Result<toml::table> ParseConfig(std::string_view source, const std::filesystem::path& file) {
  try {
    return toml::parse(source);
  } catch (const toml::parse_error& error) {
    return Err<toml::table>(ErrorCategory::kConfig,
                            std::format("{}: {}", file.string(), error.description()));
  }
}

Result<void> WriteConfig(const std::filesystem::path& file, std::string_view source) {
  // Resolve a symlink so writing through the config path preserves the original link.
  std::error_code ec;
  const auto target =
      std::filesystem::is_symlink(file, ec) ? std::filesystem::canonical(file, ec) : file;
  if (target.empty()) {
    return Err(ErrorCategory::kIO, std::format("cannot resolve {}", file.string()));
  }
  return platform::WriteHostFile(target, source);
}

void WriteSetting(toml::table& table, std::string_view key, SettingType type,
                  std::string_view text) {
  switch (type) {
    case SettingType::kBool: {
      bool value{};
      detail::ParseSetting(text, value);
      table.insert_or_assign(key, value);
      break;
    }
    case SettingType::kI32:
    case SettingType::kI64: {
      i64 value{};
      detail::ParseSetting(text, value);
      table.insert_or_assign(key, value);
      break;
    }
    case SettingType::kU32:
    case SettingType::kU64: {
      u64 value{};
      detail::ParseSetting(text, value);
      // TOML integers are signed 64-bit. The loader also accepts decimal strings.
      if (value > static_cast<u64>(std::numeric_limits<i64>::max()))
        table.insert_or_assign(key, detail::RenderSetting(value));
      else
        table.insert_or_assign(key, static_cast<i64>(value));
      break;
    }
    case SettingType::kF64: {
      f64 value{};
      detail::ParseSetting(text, value);
      table.insert_or_assign(key, value);
      break;
    }
    default:
      table.insert_or_assign(key, text);
      break;
  }
}

size_t SourceStart(std::string_view source) {
  return source.starts_with("\xef\xbb\xbf") ? 3 : 0;
}

size_t ByteOffset(std::string_view source, toml::source_position position) {
  // The parser reports columns in Unicode code points. Edits use UTF-8 byte offsets.
  size_t offset = SourceStart(source);
  for (size_t line = 1; line < position.line; ++line) {
    const size_t newline = source.find('\n', offset);
    if (newline == std::string_view::npos)
      return source.size();
    offset = newline + 1;
  }
  for (size_t column = 1; column < position.column && offset < source.size(); ++column) {
    do {
      ++offset;
    } while (offset < source.size() && (static_cast<unsigned char>(source[offset]) & 0xc0) == 0x80);
  }
  return offset;
}

struct PreferenceLocation {
  toml::node* node = nullptr;
  toml::table* inline_table = nullptr;
  std::string inline_scope;
};

PreferenceLocation FindPreference(toml::table& table, std::string_view scope,
                                  const std::set<std::string, std::less<>>& names) {
  // Match the traversal order and flattened names used when loading the file.
  PreferenceLocation result;
  for (auto&& [key, node] : table) {
    const std::string name = KeyPath(scope, key.str());
    if (auto* child = node.as_table()) {
      auto found = FindPreference(*child, name, names);
      if (found.node) {
        if (child->is_inline()) {
          found.inline_table = child;
          found.inline_scope = name;
        }
        result = std::move(found);
      }
    } else if (names.contains(name)) {
      result = {&node, nullptr, {}};
    }
  }
  return result;
}

std::string ReplaceValue(std::string source, const toml::node& node, std::string_view value) {
  const size_t start = ByteOffset(source, node.source().begin);
  const size_t end = ByteOffset(source, node.source().end);
  source.replace(start, end - start, value);
  return source;
}

constexpr auto kInlineFlags = toml::toml_formatter::default_flags &
                              ~toml::format_flags::allow_multi_line_strings;

void RemovePreference(std::string& source, const PreferenceLocation& location,
                      const std::set<std::string, std::less<>>& names) {
  if (auto* table = location.inline_table) {
    const size_t start = ByteOffset(source, table->source().begin);
    const size_t end = ByteOffset(source, table->source().end);
    EraseSettings(*table, location.inline_scope, names);
    std::ostringstream out;
    out << toml::toml_formatter{*table, kInlineFlags};
    source.replace(start, end - start, out.str());
    return;
  }

  const size_t value_begin = ByteOffset(source, location.node->source().begin);
  const size_t value_end = ByteOffset(source, location.node->source().end);
  const size_t previous_newline = value_begin ? source.rfind('\n', value_begin - 1) : source.npos;
  const size_t line_begin =
      previous_newline == source.npos ? SourceStart(source) : previous_newline + 1;
  const size_t newline = source.find('\n', value_end);
  const size_t comment = source.find('#', value_end);
  const size_t line_end = newline == source.npos ? source.size() : newline + 1;
  source.erase(line_begin, std::min(comment, line_end) - line_begin);
}

bool HasInsertedValue(std::string_view source, std::string_view name) {
  try {
    return static_cast<bool>(toml::parse(source).at_path(name));
  } catch (const toml::parse_error&) {
    return false;
  }
}

std::optional<std::string> InsertValue(std::string_view source, const toml::table& root,
                                       std::string_view name, std::string_view value) {
  const std::string_view newline = source.find("\r\n") != source.npos ? "\r\n" : "\n";
  const toml::table* parent = &root;
  std::string_view relative = name;
  std::vector<std::pair<const toml::table*, std::string_view>> scopes;
  for (auto dot = relative.find('.'); dot != relative.npos; dot = relative.find('.')) {
    parent = parent->get_as<toml::table>(relative.substr(0, dot));
    if (!parent)
      break;
    relative.remove_prefix(dot + 1);
    scopes.emplace_back(parent, relative);
  }
  for (const auto& [table, key] : std::views::reverse(scopes)) {
    std::string edited(source);
    if (table->is_inline()) {
      const size_t end = ByteOffset(source, table->source().end);
      if (end == 0 || source[end - 1] != '}')
        continue;
      size_t insert_at = end - 1;
      while (insert_at > 0 && (source[insert_at - 1] == ' ' || source[insert_at - 1] == '\t')) {
        --insert_at;
      }
      edited.insert(insert_at, std::format("{}{} = {}", table->empty() ? "" : ", ", key, value));
    } else {
      const size_t begin = ByteOffset(source, table->source().begin);
      if (begin == source.size() || source[begin] != '[')
        continue;
      // Dotted table headers also give their implicit parents a source position.
      // Validate that this header directs the new assignment to the intended table.
      const size_t end = source.find('\n', begin);
      if (end == source.npos) {
        edited += std::format("{}{} = {}{}", newline, key, value, newline);
      } else {
        edited.insert(end + 1, std::format("{} = {}{}", key, value, newline));
      }
    }
    if (HasInsertedValue(edited, name))
      return edited;
  }
  // A root dotted assignment works for a new scope or a scope defined with dotted keys.
  // Keep leading comments and the byte-order mark before the first assignment.
  size_t begin = SourceStart(source);
  while (begin < source.size()) {
    const size_t end = source.find('\n', begin);
    const auto line = source.substr(begin, end == source.npos ? end : end - begin);
    const auto content = line.find_first_not_of(" \t\r");
    if (content != line.npos && line[content] != '#')
      break;
    if (end == source.npos) {
      std::string edited(source);
      edited += std::format("{}{} = {}{}", newline, name, value, newline);
      if (HasInsertedValue(edited, name))
        return edited;
      return std::nullopt;
    }
    begin = end + 1;
  }
  std::string edited(source);
  edited.insert(begin, std::format("{} = {}{}", name, value, newline));
  if (HasInsertedValue(edited, name))
    return edited;
  return std::nullopt;
}

Result<void> CollectLeaves(const toml::table& table, const std::string& prefix,
                           const std::filesystem::path& file,
                           std::vector<std::pair<std::string, std::string>>& out) {
  for (auto&& [key, node] : table) {
    std::string name =
        prefix.empty() ? std::string(key.str()) : prefix + "." + std::string(key.str());
    if (auto* child = node.as_table()) {
      REX_TRY_VOID(CollectLeaves(*child, name, file, out));
    } else if (node.is_array()) {
      return Err(ErrorCategory::kConfig,
                 std::format("{}: key '{}' is an array", file.string(), name));
    } else if (auto* b = node.as_boolean()) {
      out.emplace_back(name, b->get() ? "true" : "false");
    } else if (auto* i = node.as_integer()) {
      out.emplace_back(name, std::to_string(i->get()));
    } else if (auto* f = node.as_floating_point()) {
      out.emplace_back(name, detail::RenderSetting(f->get()));
    } else if (auto* s = node.as_string()) {
      out.emplace_back(name, s->get());
    }
  }
  return Ok();
}

}  // namespace

Result<void> SettingsRegistry::SetPreference(const std::filesystem::path& file,
                                             std::string_view name, std::string_view text) {
  const PreferenceEdit edit{name, text};
  return EditPreferences(file, {&edit, 1});
}

Result<void> SettingsRegistry::SetPreferences(
    const std::filesystem::path& file,
    std::span<const std::pair<std::string, std::string>> edits) {
  std::vector<PreferenceEdit> batch;
  batch.reserve(edits.size());
  for (const auto& [name, text] : edits) batch.emplace_back(name, text);
  return EditPreferences(file, batch);
}

Result<void> SettingsRegistry::ResetPreference(const std::filesystem::path& file,
                                               std::string_view name) {
  const PreferenceEdit edit{name, std::nullopt};
  return EditPreferences(file, {&edit, 1});
}

Result<void> SettingsRegistry::EditPreferences(const std::filesystem::path& file,
                                               std::span<const PreferenceEdit> edits) {
  struct ValidatedEdit {
    SettingBase* setting;
    SettingLayer layer;
    std::string value;
    bool reset;
    bool persist;
  };

  std::lock_guard lock(state_->mutex);
  std::vector<ValidatedEdit> validated;
  validated.reserve(edits.size());
  for (const auto& [name, text] : edits) {
    REX_TRY(auto setting, Find(ResolveAlias(name)));
    const auto& title_default = setting->state_->title_default;
    const auto baseline_layer = title_default ? SettingLayer::kTitle : SettingLayer::kDefault;
    const bool session_only = setting->state_->launch_override.has_value();
    auto value = text ? std::string(*text)
                      : (title_default ? *title_default : setting->GetDefaultText());
    REX_TRY_VOID(setting->CheckWrite(SettingLayer::kRuntime, value));
    const auto layer = text || session_only ? SettingLayer::kRuntime : baseline_layer;
    const bool persist = !file.empty() && !session_only &&
                         (!text || !setting->GetConstraints().no_save);
    validated.push_back({setting, layer, std::move(value), !text, persist});
  }

  std::optional<std::string> source;
  bool changed = false;
  for (const auto& edit : validated) {
    if (!edit.persist) continue;
    if (!source) {
      REX_TRY(auto loaded, ReadConfig(file));
      source = std::move(loaded);
    }
    REX_TRY(auto root, ParseConfig(*source, file));
    const std::string& canonical = edit.setting->GetName();
    std::set<std::string, std::less<>> names{canonical};
    for (const auto& [alias, target] : state_->aliases) {
      if (target == canonical) names.insert(alias);
    }
    auto existing = FindPreference(root, {}, names);
    if (edit.reset) {
      while (existing.node) {
        RemovePreference(*source, existing, names);
        changed = true;
        REX_TRY(auto parsed, ParseConfig(*source, file));
        root = std::move(parsed);
        existing = FindPreference(root, {}, names);
      }
      continue;
    }

    toml::table rendered;
    WriteSetting(rendered, "value", edit.setting->GetType(), edit.value);
    std::ostringstream printed;
    printed << toml::toml_formatter{*rendered.get("value"), kInlineFlags};
    const std::string literal = printed.str();
    if (existing.node && !existing.node->is_value()) {
      return Err(ErrorCategory::kConfig,
                 std::format("{}: '{}' is not a scalar setting", file.string(), canonical));
    }
    if (existing.node) {
      *source = ReplaceValue(std::move(*source), *existing.node, literal);
    } else {
      auto edited = InsertValue(*source, root, canonical, literal);
      if (!edited) {
        return Err(ErrorCategory::kConfig,
                   std::format("{}: could not insert '{}'", file.string(), canonical));
      }
      *source = std::move(*edited);
    }
    changed = true;
  }
  if (changed) {
    REX_TRY_VOID(ParseConfig(*source, file));
    REX_TRY_VOID(WriteConfig(file, *source));
  }
  for (const auto& edit : validated) {
    REX_TRY_VOID(edit.setting->StoreText(edit.layer, edit.value));
  }
  return Ok();
}

Result<void> SettingsRegistry::Save(const std::filesystem::path& file) const {
  std::lock_guard lock(state_->mutex);
  REX_TRY(auto source, ReadConfig(file));
  REX_TRY(auto root, ParseConfig(source, file));
  std::set<std::string, std::less<>> erase_names;
  std::vector<SettingBase*> write_settings;
  for (const auto& [name, setting] : state_->settings) {
    const SettingLayer layer = setting->GetLayer();
    const bool persistent = !setting->state_->launch_override &&
                            (layer == SettingLayer::kFile || layer == SettingLayer::kRuntime);
    if (!persistent && !setting->GetConstraints().no_save)
      continue;
    erase_names.insert(name);
    if (!setting->GetConstraints().no_save &&
        (setting->state_->title_default || setting->GetText() != setting->GetDefaultText())) {
      write_settings.push_back(setting);
    }
  }
  for (const auto& [alias, target] : state_->aliases) {
    if (erase_names.contains(target))
      erase_names.insert(alias);
  }
  EraseSettings(root, {}, erase_names);
  for (const auto* setting : write_settings) {
    const std::string_view name = setting->GetName();
    const size_t dot = name.rfind('.');
    toml::table& table = TableFor(root, name.substr(0, dot));
    WriteSetting(table, name.substr(dot + 1), setting->GetType(), setting->GetText());
  }
  std::ostringstream out;
  out << root << "\n";
  return WriteConfig(file, out.str());
}

Result<void> SettingsRegistry::Load(const std::filesystem::path& file, SettingLayer layer) {
  toml::table parsed;
  try {
    parsed = toml::parse_file(file.string());
  } catch (const toml::parse_error& error) {
    return Err(ErrorCategory::kConfig,
               std::format("{}: {}", file.string(), std::string(error.description())));
  }
  std::vector<std::pair<std::string, std::string>> leaves;
  REX_TRY_VOID(CollectLeaves(parsed, {}, file, leaves));
  for (auto& [name, text] : leaves) {
    if (auto r = SetText(layer, name, text); !r) {
      return Err(ErrorCategory::kConfig,
                 std::format("{}: {}", file.string(), r.error().GetDescription()));
    }
  }
  return Ok();
}

}  // namespace rex
