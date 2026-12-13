#include <format>
#include <limits>
#include <ranges>
#include <sstream>

#include <toml++/toml.hpp>

#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/utility.h>

#include "base/settings/settings_internal.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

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

using ConfigSource = std::optional<std::string>;

Result<ConfigSource> ReadConfig(const std::filesystem::path& file) {
  std::error_code ec;
  const auto type = std::filesystem::symlink_status(file, ec).type();
  if (type == std::filesystem::file_type::not_found)
    return ConfigSource{};
  if (ec || type != std::filesystem::file_type::regular) {
    return Err<ConfigSource>(ErrorCategory::kIO,
                             std::format("cannot read {}", string::PathToUTF8(file)));
  }
  auto data = platform::ReadHostFile(file);
  if (!data) {
    // An external editor can delete the target after the type check.
    if (std::filesystem::symlink_status(file, ec).type() == std::filesystem::file_type::not_found)
      return ConfigSource{};
    return std::unexpected(data.error());
  }
  return ConfigSource(std::in_place, data->begin(), data->end());
}

Result<toml::table> ParseConfig(std::string_view source, const std::filesystem::path& file) {
  try {
    return toml::parse(source);
  } catch (const toml::parse_error& error) {
    return Err<toml::table>(ErrorCategory::kConfig,
                            std::format("{}: {}", file.string(), error.description()));
  }
}

Result<std::filesystem::path> ResolveConfig(const std::filesystem::path& file) {
  using Path = std::filesystem::path;
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(file, ec);
  if (!ec) {
    // A dangling config symlink is an error. An ordinary missing file can be created.
    const auto type = std::filesystem::symlink_status(absolute, ec).type();
    if (!ec || type == std::filesystem::file_type::not_found) {
      auto target = type == std::filesystem::file_type::symlink
                        ? std::filesystem::canonical(absolute, ec)
                        : std::filesystem::weakly_canonical(absolute, ec);
      if (!ec)
        return target;
    }
  }
  return Err<Path>(ErrorCategory::kIO, std::format("cannot resolve {}", string::PathToUTF8(file)));
}

class ConfigLock : NonCopyable {
 public:
  Result<void> Acquire(const std::filesystem::path& target) {
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
      return Err(ErrorCategory::kIO,
                 std::format("cannot create the folder of {}", string::PathToUTF8(target)));
    }
    auto path = target;
    // Keep the sidecar across transactions so waiting writers share the same lock
    // even when the TOML is replaced by rename.
    path += ".lock";
#if REX_PLATFORM_WIN32
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    OVERLAPPED region{};
    if (handle_ != INVALID_HANDLE_VALUE && LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0,
                                                      &region)) {
      return Ok();
    }
#else
    fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0666);
    if (fd_ >= 0) {
      int status;
      do {
        status = flock(fd_, LOCK_EX);
      } while (status != 0 && errno == EINTR);
      if (status == 0)
        return Ok();
    }
#endif
    return Err(ErrorCategory::kIO, std::format("cannot lock {}", string::PathToUTF8(path)));
  }

  ~ConfigLock() {
#if REX_PLATFORM_WIN32
    if (handle_ != INVALID_HANDLE_VALUE)
      CloseHandle(handle_);
#else
    if (fd_ >= 0)
      close(fd_);
#endif
  }

 private:
#if REX_PLATFORM_WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

template <typename Edit>
Result<std::filesystem::path> UpdateConfig(const std::filesystem::path& file, Edit edit) {
  constexpr int kMaxAttempts = 4;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    REX_TRY(auto target, ResolveConfig(file));
    ConfigLock lock;
    REX_TRY_VOID(lock.Acquire(target));
    REX_TRY(auto locked_target, ResolveConfig(file));
    if (locked_target != target)
      continue;

    REX_TRY(auto source, ReadConfig(target));
    auto updated = edit(target, source ? std::string_view(*source) : std::string_view{});
    const auto still_current = [&]() -> Result<bool> {
      REX_TRY(auto current_target, ResolveConfig(file));
      if (current_target != target)
        return false;
      REX_TRY(auto current, ReadConfig(target));
      return current == source;
    };
    // Editors without the sidecar lock can still change the file. Recheck after
    // staging the replacement to keep the interval before rename as short as possible.
    auto replaced = updated && *updated
                        ? platform::WriteHostFileIf(target, **updated, still_current)
                        : still_current();
    if (!replaced)
      return std::unexpected(replaced.error());
    if (*replaced) {
      if (!updated)
        return std::unexpected(updated.error());
      return target;
    }
  }
  return Err<std::filesystem::path>(
      ErrorCategory::kIO,
      std::format("{} changed repeatedly while saving", string::PathToUTF8(file)));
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

Result<ConfigSource> EditPreferenceSource(
    std::string_view original, const std::filesystem::path& file, std::string_view canonical,
    const std::set<std::string, std::less<>>& names, const std::optional<std::string>& literal) {
  REX_TRY(auto root, ParseConfig(original, file));
  auto existing = FindPreference(root, {}, names);

  if (!literal) {
    if (!existing.node)
      return ConfigSource{};

    std::string source(original);
    do {
      RemovePreference(source, existing, names);
      REX_TRY(auto parsed, ParseConfig(source, file));
      root = std::move(parsed);
      existing = FindPreference(root, {}, names);
    } while (existing.node);
    return ConfigSource(std::move(source));
  }

  if (existing.node && !existing.node->is_value()) {
    return Err<ConfigSource>(
        ErrorCategory::kConfig,
        std::format("{}: '{}' is not a scalar setting", file.string(), canonical));
  }
  if (existing.node) {
    auto source = ReplaceValue(std::string(original), *existing.node, *literal);
    REX_TRY_VOID(ParseConfig(source, file));
    return ConfigSource(std::move(source));
  }
  if (auto edited = InsertValue(original, root, canonical, *literal))
    return edited;
  return Err<ConfigSource>(ErrorCategory::kConfig,
                           std::format("{}: could not insert '{}'", file.string(), canonical));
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
    bool persist;
    std::string canonical;
    std::set<std::string, std::less<>> names;
    std::optional<std::string> literal;
  };

  std::lock_guard lock(state_->mutex);
  std::vector<ValidatedEdit> validated;
  validated.reserve(edits.size());
  bool any_persist = false;
  for (const auto& [name, text] : edits) {
    REX_TRY(auto setting, Find(ResolveAlias(name)));
    const auto& title_default = setting->state_->title_default;
    const auto baseline_layer = title_default ? SettingLayer::kTitle : SettingLayer::kDefault;
    const bool session_only = setting->state_->launch_override.has_value();
    auto value = text ? std::string(*text)
                      : (title_default ? *title_default : setting->GetDefaultText());
    REX_TRY_VOID(setting->CheckWrite(SettingLayer::kRuntime, value));
    const auto layer = text || session_only ? SettingLayer::kRuntime : baseline_layer;
    const bool persist =
        !file.empty() && !session_only && (!text || !setting->GetConstraints().no_save);
    std::string canonical;
    std::set<std::string, std::less<>> names;
    std::optional<std::string> literal;
    if (persist) {
      any_persist = true;
      canonical = setting->GetName();
      names.insert(canonical);
      for (const auto& [alias, target] : state_->aliases) {
        if (target == canonical)
          names.insert(alias);
      }
      if (text) {
        toml::table rendered;
        WriteSetting(rendered, "value", setting->GetType(), value);
        std::ostringstream printed;
        printed << toml::toml_formatter{*rendered.get("value"), kInlineFlags};
        literal = std::move(printed).str();
      }
    }
    validated.push_back({setting, layer, std::move(value), persist, std::move(canonical),
                         std::move(names), std::move(literal)});
  }

  std::optional<std::filesystem::path> updated_target;
  if (any_persist) {
    REX_TRY(auto target,
            UpdateConfig(file, [&](const auto&, std::string_view initial) -> Result<ConfigSource> {
              std::string current(initial);
              bool changed = false;
              for (const auto& edit : validated) {
                if (!edit.persist)
                  continue;
                REX_TRY(auto edited, EditPreferenceSource(current, file, edit.canonical, edit.names,
                                                          edit.literal));
                if (edited) {
                  current = std::move(*edited);
                  changed = true;
                }
              }
              return changed ? ConfigSource(std::move(current)) : ConfigSource{};
            }));
    updated_target = std::move(target);
  }

  for (const auto& edit : validated) {
    REX_TRY_VOID(edit.setting->StoreText(edit.layer, edit.value));
    if (edit.persist && updated_target) {
      state_->config_baselines[*updated_target].insert_or_assign(edit.canonical,
                                                                 edit.setting->GetText());
    }
  }
  return Ok();
}

Result<void> SettingsRegistry::Save(const std::filesystem::path& file) const {
  std::lock_guard lock(state_->mutex);
  State::ConfigValues saved;
  const auto edit = [&](const std::filesystem::path& target,
                        std::string_view source) -> Result<ConfigSource> {
    saved.clear();
    const auto baseline = state_->config_baselines.find(target);
    const bool merge = baseline != state_->config_baselines.end();
    REX_TRY(auto root, ParseConfig(source, file));
    std::set<std::string, std::less<>> erase_names;
    std::vector<const SettingBase*> write_settings;
    for (const auto& [name, setting] : state_->settings) {
      const auto layer = setting->GetLayer();
      const bool no_save = setting->GetConstraints().no_save;
      if (!no_save) {
        if (setting->state_->launch_override ||
            (layer != SettingLayer::kRuntime && (merge || layer != SettingLayer::kFile))) {
          continue;
        }
        auto text = setting->GetText();
        if (merge) {
          const auto previous = baseline->second.find(name);
          if (previous != baseline->second.end() ? text == previous->second
                                                 : setting->state_->text_before_runtime == text) {
            continue;
          }
        }
        if (setting->state_->title_default || text != setting->GetDefaultText())
          write_settings.push_back(setting);
        saved.emplace(name, std::move(text));
      }
      erase_names.insert(name);
    }
    for (const auto& [alias, name] : state_->aliases) {
      if (erase_names.contains(name))
        erase_names.insert(alias);
    }
    const bool erased = EraseSettings(root, {}, erase_names);
    if (merge && !erased && write_settings.empty())
      return ConfigSource{};
    for (const auto* setting : write_settings) {
      const std::string_view name = setting->GetName();
      const size_t dot = name.rfind('.');
      toml::table& table = TableFor(root, name.substr(0, dot));
      WriteSetting(table, name.substr(dot + 1), setting->GetType(), saved.at(setting->GetName()));
    }
    std::ostringstream out;
    out << root << "\n";
    return ConfigSource(std::move(out).str());
  };
  REX_TRY(auto target, UpdateConfig(file, edit));
  auto& baseline = state_->config_baselines[target];
  for (auto& [name, text] : saved)
    baseline.insert_or_assign(name, std::move(text));
  return Ok();
}

Result<void> SettingsRegistry::Load(const std::filesystem::path& file, SettingLayer layer) {
  std::lock_guard lock(state_->mutex);
  REX_TRY(auto target, ResolveConfig(file));
  toml::table parsed;
  try {
    parsed = toml::parse_file(target.string());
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
  auto& baseline = state_->config_baselines[target];
  for (const auto& [name, text] : leaves) {
    if (auto found = state_->settings.find(ResolveAlias(name)); found != state_->settings.end() &&
        found->second->GetLayer() == layer) {
      baseline.insert_or_assign(found->first, found->second->GetText());
    }
  }
  return Ok();
}

}  // namespace rex
