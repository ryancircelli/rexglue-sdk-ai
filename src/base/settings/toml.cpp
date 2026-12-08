#include <format>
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

void EraseSetting(toml::table& root, std::string_view name) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= name.size()) {
    const size_t dot = name.find('.', start);
    parts.emplace_back(name.substr(start, dot == std::string_view::npos ? dot : dot - start));
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  if (parts.empty()) return;
  std::vector<toml::table*> parents{&root};
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    auto* child = parents.back()->get_as<toml::table>(parts[i]);
    if (!child) return;
    parents.push_back(child);
  }
  parents.back()->erase(parts.back());
  for (size_t i = parts.size() - 1; i > 0; --i) {
    if (!parents[i]->empty()) break;
    parents[i - 1]->erase(parts[i - 1]);
  }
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

void WriteSetting(toml::table& table, std::string_view key, const SettingBase& setting) {
  const std::string text = setting.GetText();
  switch (setting.GetType()) {
    case SettingType::kBool:
      table.insert_or_assign(key, text == "true");
      break;
    case SettingType::kI32:
    case SettingType::kI64:
      table.insert_or_assign(key, static_cast<i64>(std::stoll(text)));
      break;
    case SettingType::kU32:
    case SettingType::kU64:
      table.insert_or_assign(key, static_cast<i64>(std::stoull(text)));
      break;
    case SettingType::kF64:
      table.insert_or_assign(key, std::stod(text));
      break;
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

const toml::node* PreferenceNode(const toml::table& table, std::string_view scope,
                                 std::string_view canonical,
                                 const std::map<std::string, std::string, std::less<>>& aliases) {
  // Match the order and flattened key names used when loading the file.
  const toml::node* result = nullptr;
  for (auto&& [key, node] : table) {
    const std::string name =
        scope.empty() ? std::string(key.str()) : std::format("{}.{}", scope, key.str());
    if (const auto* child = node.as_table()) {
      if (const auto* found = PreferenceNode(*child, name, canonical, aliases))
        result = found;
    } else {
      const auto alias = aliases.find(name);
      if (name == canonical || (alias != aliases.end() && alias->second == canonical)) {
        result = &node;
      }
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
  std::lock_guard lock(state_->mutex);
  auto found = Find(ResolveAlias(name));
  if (!found)
    return std::unexpected(found.error());
  SettingBase& setting = **found;
  const auto layer = setting.GetLayer();
  if (layer == SettingLayer::kEnvironment || layer == SettingLayer::kCommandLine) {
    return setting.SetText(layer, text);
  }
  REX_TRY_VOID(setting.SetText(SettingLayer::kRuntime, text));
  if (file.empty() || setting.GetConstraints().no_save)
    return Ok();

  REX_TRY(auto source, ReadConfig(file));
  REX_TRY(auto root, ParseConfig(source, file));
  const std::string& canonical = setting.GetName();
  const auto* existing = PreferenceNode(root, {}, canonical, state_->aliases);

  toml::table rendered;
  WriteSetting(rendered, "value", setting);
  std::ostringstream printed;
  constexpr auto flags = toml::toml_formatter::default_flags &
                         ~toml::format_flags::allow_multi_line_strings;
  printed << toml::toml_formatter{*rendered.get("value"), flags};
  const std::string literal = printed.str();

  if (existing && !existing->is_value()) {
    return Err(ErrorCategory::kConfig,
               std::format("{}: '{}' is not a scalar setting", file.string(), canonical));
  }
  if (existing) {
    source = ReplaceValue(std::move(source), *existing, literal);
    REX_TRY_VOID(ParseConfig(source, file));
  } else {
    auto edited = InsertValue(source, root, canonical, literal);
    if (!edited) {
      return Err(ErrorCategory::kConfig,
                 std::format("{}: could not insert '{}'", file.string(), canonical));
    }
    source = std::move(*edited);
  }
  return WriteConfig(file, source);
}

Result<void> SettingsRegistry::Save(const std::filesystem::path& file) const {
  std::lock_guard lock(state_->mutex);
  REX_TRY(auto source, ReadConfig(file));
  REX_TRY(auto root, ParseConfig(source, file));
  for (auto& [name, setting] : state_->settings) {
    const SettingLayer layer = setting->GetLayer();
    const bool persistent_layer = layer == SettingLayer::kFile || layer == SettingLayer::kRuntime;
    if (setting->GetConstraints().no_save ||
        (persistent_layer && setting->GetText() == setting->GetDefaultText())) {
      EraseSetting(root, name);
      continue;
    }
    if (!persistent_layer)
      continue;
    const size_t dot = name.rfind('.');
    toml::table& table = TableFor(root, std::string_view(name).substr(0, dot));
    WriteSetting(table, std::string_view(name).substr(dot + 1), *setting);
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
