// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace rex::cvar {
enum class Lifecycle { kHotReload, kRequiresRestart };
enum class Source { kDefault, kConfigFile, kEnvironment, kCommandLine, kRuntime };

class EntryBase {
 public:
  explicit EntryBase(std::string_view name) : name(name) {}
  virtual ~EntryBase() = default;
  std::string name;
  Source source = Source::kDefault;
  virtual bool SetText(std::string_view text) = 0;
  virtual std::string GetText() const = 0;
  virtual void ResetToDefault() = 0;
};

inline std::vector<EntryBase*>& Entries() {
  static std::vector<EntryBase*> entries;
  return entries;
}

inline Source GetFlagSource(std::string_view name) {
  for (const auto* entry : Entries()) {
    if (entry->name == name) return entry->source;
  }
  return Source::kDefault;
}

inline bool HasNonDefaultValue(std::string_view name) {
  return GetFlagSource(name) != Source::kDefault;
}

inline bool SetFlagByName(std::string_view name, std::string_view text,
                          Source source = Source::kCommandLine) {
  for (auto* entry : Entries()) {
    if (entry->name == name) {
      if (!entry->SetText(text)) return false;
      entry->source = source;
      return true;
    }
  }
  return false;
}

inline std::string EnvironmentName(std::string_view name) {
  std::string result;
  result.reserve(name.size() + 4);
  for (unsigned char c : name) {
    if (std::isalnum(c)) {
      result += static_cast<char>(std::toupper(c));
    } else {
      result += '_';
    }
  }
  return "REX_" + result;
}

inline void ApplyEnvironment() {
  for (auto* entry : Entries()) {
    const std::string key = EnvironmentName(entry->name);
    if (const char* value = std::getenv(key.c_str())) {
      if (entry->SetText(value)) entry->source = Source::kEnvironment;
    }
  }
}

inline void ResetAllToDefaults() {
  for (auto* entry : Entries()) {
    entry->ResetToDefault();
  }
}
}  // namespace rex::cvar

template <typename T>
class MetalCvarRef final : public rex::cvar::EntryBase {
 public:
  MetalCvarRef(std::string_view name, const T& default_value)
      : EntryBase(name), default_value_(default_value), value(default_value) {
    rex::cvar::Entries().push_back(this);
  }

  void ResetToDefault() override {
    value = default_value_;
    source = rex::cvar::Source::kDefault;
  }

  MetalCvarRef& lifecycle(rex::cvar::Lifecycle) { return *this; }
  MetalCvarRef& range(T, T) { return *this; }
  MetalCvarRef& allowed(std::initializer_list<const char*>) { return *this; }

  T& Get() { return value; }
  const T& Get() const { return value; }
  operator T&() { return value; }
  operator const T&() const { return value; }

  std::string GetText() const override {
    if constexpr (std::is_same_v<T, bool>) {
      return value ? "true" : "false";
    } else if constexpr (std::is_same_v<T, std::string>) {
      return value;
    } else {
      return std::to_string(value);
    }
  }

  bool SetText(std::string_view text) override {
    if constexpr (std::is_same_v<T, bool>) {
      std::string lowered(text);
      std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (lowered == "1" || lowered == "true" || lowered == "on" || lowered == "yes") {
        value = true;
      } else if (lowered == "0" || lowered == "false" || lowered == "off" || lowered == "no") {
        value = false;
      } else {
        return false;
      }
      return true;
    } else if constexpr (std::is_same_v<T, std::string>) {
      value = text;
      return true;
    } else if constexpr (std::is_same_v<T, double>) {
      char* end = nullptr;
      const std::string copy(text);
      const double parsed = std::strtod(copy.c_str(), &end);
      if (end == copy.c_str() || *end) return false;
      value = parsed;
      return true;
    } else {
      T parsed{};
      const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
      if (result.ec != std::errc() || result.ptr != text.data() + text.size()) return false;
      value = parsed;
      return true;
    }
  }

 private:
  T default_value_;
  T value;
};

template <typename T>
MetalCvarRef<T>& MetalCvarMake(std::string_view name, const T& value) {
  return *new MetalCvarRef<T>(name, value);
}
