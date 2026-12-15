#include "xam/achievement_manager.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/string/text.h>
#include <rex/xam/achievement_callback.h>
#include <toml++/toml.hpp>

#include "xam/xam_state.h"

namespace {

struct GlobalAchievementCallbackState {
  std::mutex mutex;
  RexAchievementUnlockCallback callback = nullptr;
  void* user_data = nullptr;

  ~GlobalAchievementCallbackState() {
    std::lock_guard lock(mutex);
    callback = nullptr;
    user_data = nullptr;
  }
};

GlobalAchievementCallbackState& GlobalCallbackState() {
  static GlobalAchievementCallbackState state;
  return state;
}

void DispatchGlobalAchievementCallback(rex::u32 title_id, const rex::Achievement& achievement) {
  RexAchievementUnlockCallback cb = nullptr;
  void* user_data = nullptr;
  {
    auto& state = GlobalCallbackState();
    std::lock_guard lock(state.mutex);
    cb = state.callback;
    user_data = state.user_data;
  }
  if (!cb) {
    return;
  }
  const std::string& description =
      !achievement.description.empty() ? achievement.description
                                       : achievement.unachieved_description;
  cb(title_id, achievement.id, achievement.gamerscore, achievement.label.c_str(),
     description.c_str(), user_data);
}

// Xbox 360 XACHIEVEMENT_DETAILS_SHOWUNACHIEVED (bit 3).
// When achievement flags are populated from XDBF/SPA and this bit is clear, the achievement is
// hidden while locked (secret).
constexpr rex::u32 kAchievementFlagShowUnachieved = 0x00000008u;

bool IsSecretAchievementFlags(rex::u32 flags) {
  return flags != 0 && (flags & kAchievementFlagShowUnachieved) == 0;
}

std::string FormatTitleIdHex(rex::u32 title_id) {
  return std::format("{:08X}", title_id);
}

std::optional<rex::u32> ParseTitleIdHex(std::string_view text, bool require_exact_8_digits) {
  if (!require_exact_8_digits && text.size() >= 2 && text[0] == '0' &&
      (text[1] == 'x' || text[1] == 'X')) {
    text.remove_prefix(2);
  }
  if (text.empty() || text.size() > 8) {
    return std::nullopt;
  }
  if (require_exact_8_digits && text.size() != 8) {
    return std::nullopt;
  }
  rex::u32 value = 0;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  auto [ptr, ec] = std::from_chars(begin, end, value, 16);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

std::string FormatFileTimeUtcIso8601(rex::u64 filetime) {
  if (filetime == 0) {
    return "";
  }
  // Clamp at 9999-12-31T23:59:59Z in FILETIME ticks so year stays 4 digits.
  constexpr rex::u64 kMaxFileTime = 2650467743999999999ULL;
  const rex::u64 clamped = std::min(filetime, kMaxFileTime);
  const auto tp = rex::WinSystemClock::FromFileTime(clamped);
  const auto sys_tp = rex::WinSystemClock::to_sys(tp);
  const auto secs = std::chrono::floor<std::chrono::seconds>(sys_tp);
  const auto days = std::chrono::floor<std::chrono::days>(secs);
  const std::chrono::year_month_day ymd{days};
  const std::chrono::hh_mm_ss hms{secs - days};
  return std::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}Z",
                     static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
                     static_cast<unsigned>(ymd.day()), static_cast<int>(hms.hours().count()),
                     static_cast<int>(hms.minutes().count()),
                     static_cast<int>(hms.seconds().count()));
}

std::optional<rex::u64> ParseUtcIso8601ToFileTime(std::string_view iso) {
  // Expected: YYYY-MM-DDTHH:MM:SSZ (or with optional fractional seconds .sss...Z).
  if (iso.size() < 20 || iso[4] != '-' || iso[7] != '-' ||
      (iso[10] != 'T' && iso[10] != 't') || iso[13] != ':' || iso[16] != ':') {
    return std::nullopt;
  }
  auto parse_digits = [](std::string_view part) -> std::optional<int> {
    if (part.empty()) {
      return std::nullopt;
    }
    int out = 0;
    const char* begin = part.data();
    const char* end = part.data() + part.size();
    auto [ptr, ec] = std::from_chars(begin, end, out, 10);
    if (ec != std::errc{} || ptr != end) {
      return std::nullopt;
    }
    return out;
  };

  auto year = parse_digits(iso.substr(0, 4));
  auto month = parse_digits(iso.substr(5, 2));
  auto day = parse_digits(iso.substr(8, 2));
  auto hour = parse_digits(iso.substr(11, 2));
  auto minute = parse_digits(iso.substr(14, 2));
  auto second = parse_digits(iso.substr(17, 2));
  if (!year || !month || !day || !hour || !minute || !second) {
    return std::nullopt;
  }
  if (*year < 1601 || *month < 1 || *month > 12 || *day < 1 || *day > 31 || *hour < 0 ||
      *hour > 23 || *minute < 0 || *minute > 59 || *second < 0 || *second > 59) {
    return std::nullopt;
  }

  rex::i64 extra_ticks = 0;
  std::string_view tail = iso.substr(19);
  if (!tail.empty() && tail.front() == '.') {
    tail.remove_prefix(1);
    size_t frac_digits = 0;
    rex::i64 scale = 1000000;  // first fractional digit = 100ms = 1,000,000 FILETIME ticks
    while (frac_digits < tail.size() && tail[frac_digits] >= '0' && tail[frac_digits] <= '9') {
      if (scale > 0) {
        extra_ticks += static_cast<rex::i64>(tail[frac_digits] - '0') * scale;
        scale /= 10;
      }
      ++frac_digits;
    }
    if (frac_digits == 0) {
      return std::nullopt;
    }
    tail.remove_prefix(frac_digits);
  }
  if (tail != "Z" && tail != "z") {
    return std::nullopt;
  }

  const std::chrono::year_month_day ymd{
      std::chrono::year{*year}, std::chrono::month{static_cast<unsigned>(*month)},
      std::chrono::day{static_cast<unsigned>(*day)}};
  if (!ymd.ok()) {
    return std::nullopt;
  }
  const std::chrono::sys_seconds stamp = std::chrono::sys_days{ymd} + std::chrono::hours{*hour} +
                                         std::chrono::minutes{*minute} +
                                         std::chrono::seconds{*second};
  const auto filetime_tp = rex::WinSystemClock::from_sys(stamp) + rex::HundredNanoseconds{extra_ticks};
  return rex::WinSystemClock::ToFileTime(filetime_tp);
}

void AppendJsonEscapedString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const unsigned char ch : text) {
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20) {
          out += std::format("\\u{:04x}", static_cast<unsigned>(ch));
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out.push_back('"');
}

struct JsonValue {
  using Array = std::vector<JsonValue>;
  using Object = std::vector<std::pair<std::string, JsonValue>>;
  using Storage = std::variant<std::nullptr_t, bool, rex::i64, rex::u64, double, std::string, Array,
                               Object>;

  Storage value = nullptr;

  const Object* AsObject() const { return std::get_if<Object>(&value); }
  const Array* AsArray() const { return std::get_if<Array>(&value); }
  const std::string* AsString() const { return std::get_if<std::string>(&value); }
  const bool* AsBool() const { return std::get_if<bool>(&value); }

  std::optional<rex::u64> AsU64() const {
    if (const auto* v = std::get_if<rex::u64>(&value)) {
      return *v;
    }
    if (const auto* v = std::get_if<rex::i64>(&value)) {
      if (*v >= 0) {
        return static_cast<rex::u64>(*v);
      }
    }
    return std::nullopt;
  }

  const JsonValue* Find(std::string_view key) const {
    const auto* obj = AsObject();
    if (!obj) {
      return nullptr;
    }
    for (const auto& [k, v] : *obj) {
      if (k == key) {
        return &v;
      }
    }
    return nullptr;
  }
};

class JsonParser {
 public:
  explicit JsonParser(std::string_view input) : input_(input) {}

  std::optional<JsonValue> Parse() {
    SkipWhitespace();
    auto root = ParseValue(0);
    if (!root) {
      return std::nullopt;
    }
    SkipWhitespace();
    if (pos_ != input_.size()) {
      return std::nullopt;
    }
    return root;
  }

 private:
  static constexpr int kMaxDepth = 32;

  void SkipWhitespace() {
    while (pos_ < input_.size()) {
      const char c = input_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  std::optional<JsonValue> ParseValue(int depth) {
    if (depth > kMaxDepth) {
      return std::nullopt;
    }
    SkipWhitespace();
    if (pos_ >= input_.size()) {
      return std::nullopt;
    }
    const char c = input_[pos_];
    if (c == '{') {
      return ParseObject(depth + 1);
    }
    if (c == '[') {
      return ParseArray(depth + 1);
    }
    if (c == '"') {
      auto str = ParseString();
      if (!str) {
        return std::nullopt;
      }
      return JsonValue{std::move(*str)};
    }
    if (c == 't') {
      if (input_.substr(pos_, 4) == "true") {
        pos_ += 4;
        return JsonValue{true};
      }
      return std::nullopt;
    }
    if (c == 'f') {
      if (input_.substr(pos_, 5) == "false") {
        pos_ += 5;
        return JsonValue{false};
      }
      return std::nullopt;
    }
    if (c == 'n') {
      if (input_.substr(pos_, 4) == "null") {
        pos_ += 4;
        return JsonValue{nullptr};
      }
      return std::nullopt;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return ParseNumber();
    }
    return std::nullopt;
  }

  std::optional<JsonValue> ParseObject(int depth) {
    ++pos_;  // '{'
    SkipWhitespace();
    JsonValue::Object obj;
    if (pos_ < input_.size() && input_[pos_] == '}') {
      ++pos_;
      return JsonValue{std::move(obj)};
    }
    while (pos_ < input_.size()) {
      SkipWhitespace();
      if (pos_ >= input_.size() || input_[pos_] != '"') {
        return std::nullopt;
      }
      auto key = ParseString();
      if (!key) {
        return std::nullopt;
      }
      SkipWhitespace();
      if (pos_ >= input_.size() || input_[pos_] != ':') {
        return std::nullopt;
      }
      ++pos_;
      auto val = ParseValue(depth);
      if (!val) {
        return std::nullopt;
      }
      obj.emplace_back(std::move(*key), std::move(*val));
      SkipWhitespace();
      if (pos_ >= input_.size()) {
        return std::nullopt;
      }
      if (input_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (input_[pos_] == '}') {
        ++pos_;
        return JsonValue{std::move(obj)};
      }
      return std::nullopt;
    }
    return std::nullopt;
  }

  std::optional<JsonValue> ParseArray(int depth) {
    ++pos_;  // '['
    SkipWhitespace();
    JsonValue::Array arr;
    if (pos_ < input_.size() && input_[pos_] == ']') {
      ++pos_;
      return JsonValue{std::move(arr)};
    }
    while (pos_ < input_.size()) {
      auto elem = ParseValue(depth);
      if (!elem) {
        return std::nullopt;
      }
      arr.push_back(std::move(*elem));
      SkipWhitespace();
      if (pos_ >= input_.size()) {
        return std::nullopt;
      }
      if (input_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (input_[pos_] == ']') {
        ++pos_;
        return JsonValue{std::move(arr)};
      }
      return std::nullopt;
    }
    return std::nullopt;
  }

  static void AppendUtf8CodePoint(std::string& out, rex::u32 cp) {
    if (cp <= 0x7Fu) {
      out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
      out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
      out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
      out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
  }

  std::optional<rex::u16> ParseHex4() {
    if (pos_ + 4 > input_.size()) {
      return std::nullopt;
    }
    rex::u16 value = 0;
    const char* begin = input_.data() + pos_;
    const char* end = begin + 4;
    auto [ptr, ec] = std::from_chars(begin, end, value, 16);
    if (ec != std::errc{} || ptr != end) {
      return std::nullopt;
    }
    pos_ += 4;
    return value;
  }

  std::optional<std::string> ParseString() {
    ++pos_;  // '"'
    std::string out;
    while (pos_ < input_.size()) {
      const unsigned char c = static_cast<unsigned char>(input_[pos_++]);
      if (c == '"') {
        return out;
      }
      if (c < 0x20) {
        return std::nullopt;
      }
      if (c != '\\') {
        out.push_back(static_cast<char>(c));
        continue;
      }
      if (pos_ >= input_.size()) {
        return std::nullopt;
      }
      const char esc = input_[pos_++];
      switch (esc) {
        case '"':
          out.push_back('"');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '/':
          out.push_back('/');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u': {
          auto unit = ParseHex4();
          if (!unit) {
            return std::nullopt;
          }
          rex::u32 cp = *unit;
          if (cp >= 0xD800u && cp <= 0xDBFFu) {
            if (pos_ + 2 > input_.size() || input_[pos_] != '\\' || input_[pos_ + 1] != 'u') {
              return std::nullopt;
            }
            pos_ += 2;
            auto low = ParseHex4();
            if (!low || *low < 0xDC00u || *low > 0xDFFFu) {
              return std::nullopt;
            }
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (static_cast<rex::u32>(*low) - 0xDC00u));
          } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            return std::nullopt;
          }
          AppendUtf8CodePoint(out, cp);
          break;
        }
        default:
          return std::nullopt;
      }
    }
    return std::nullopt;
  }

  std::optional<JsonValue> ParseNumber() {
    const size_t start = pos_;
    bool is_negative = false;
    if (input_[pos_] == '-') {
      is_negative = true;
      ++pos_;
    }
    if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
      return std::nullopt;
    }
    if (input_[pos_] == '0') {
      ++pos_;
    } else {
      while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
        ++pos_;
      }
    }
    bool is_float = false;
    if (pos_ < input_.size() && input_[pos_] == '.') {
      is_float = true;
      ++pos_;
      if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
        return std::nullopt;
      }
      while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
        ++pos_;
      }
    }
    if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
        return std::nullopt;
      }
      while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
        ++pos_;
      }
    }

    const std::string_view token = input_.substr(start, pos_ - start);
    if (is_float) {
      try {
        size_t consumed = 0;
        const double d = std::stod(std::string(token), &consumed);
        if (consumed != token.size() || !std::isfinite(d)) {
          return std::nullopt;
        }
        return JsonValue{d};
      } catch (...) {
        return std::nullopt;
      }
    }
    if (is_negative) {
      rex::i64 val = 0;
      auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), val, 10);
      if (ec != std::errc{} || ptr != token.data() + token.size()) {
        return std::nullopt;
      }
      return JsonValue{val};
    }
    rex::u64 val = 0;
    auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), val, 10);
    if (ec != std::errc{} || ptr != token.data() + token.size()) {
      return std::nullopt;
    }
    return JsonValue{val};
  }

  std::string_view input_;
  size_t pos_ = 0;
};

bool HasJsonExtension(const std::filesystem::path& path) {
  return rex::string::utf8_equal_case(rex::string::PathToUTF8(path.extension()), ".json");
}

bool LooksLikeJsonObject(std::string_view text) {
  if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
      static_cast<unsigned char>(text[1]) == 0xBB &&
      static_cast<unsigned char>(text[2]) == 0xBF) {
    text.remove_prefix(3);
  }
  const size_t first = text.find_first_not_of(" \t\r\n");
  return first != std::string_view::npos && text[first] == '{';
}

}  // namespace

extern "C" REX_XAM_API void rex_set_achievement_callback(RexAchievementUnlockCallback cb,
                                                         void* user_data) {
  auto& state = GlobalCallbackState();
  std::lock_guard lock(state.mutex);
  state.callback = cb;
  state.user_data = cb ? user_data : nullptr;
}

extern "C" REX_XAM_API uint32_t rex_achievement_chime_render(float* out, uint32_t capacity,
                                                              uint32_t sample_rate) {
  for (const char* name : {"REX_AUDIO_MUTE", "REX_APU_MUTE"}) {
    if (auto v = rex::platform::GetEnvironmentValue(name)) {
      if (*v == "1" || *v == "true" || *v == "TRUE" || *v == "True" || *v == "yes" || *v == "on") {
        return 0;
      }
    }
  }
  const std::vector<float> chime = rex::xam::SynthesizeAchievementChime(sample_rate);
  if (!out || chime.empty() || capacity < chime.size()) {
    return 0;
  }
  std::copy(chime.begin(), chime.end(), out);
  return static_cast<uint32_t>(chime.size());
}

namespace rex::xam {

std::vector<float> SynthesizeAchievementChime(u32 sample_rate) {
  if (sample_rate < 8000 || sample_rate > 192000) {
    return {};
  }
  struct Note {
    double start_s, freq_hz;
  };
  constexpr Note kNotes[] = {{0.0, 1318.51}, {0.13, 1975.53}};  // E6, then B6
  // Bell partials: frequency ratio, level, decay time constant in seconds. Slightly stretched ratios
  // give the glassy ring.
  struct Partial {
    double ratio, level, decay_s;
  };
  constexpr Partial kPartials[] = {{1.0, 1.0, 0.11}, {2.76, 0.35, 0.06}, {5.4, 0.12, 0.03}};
  constexpr double kLengthS = 0.45;
  constexpr double kAttackS = 0.004;
  constexpr double kReleaseS = 0.03;
  constexpr double kPi = 3.14159265358979323846;
  constexpr double kPeak = 0.6;

  const size_t count = static_cast<size_t>(kLengthS * sample_rate);
  std::vector<double> mix(count, 0.0);
  for (const Note& note : kNotes) {
    for (size_t i = static_cast<size_t>(note.start_s * sample_rate); i < count; ++i) {
      const double t = static_cast<double>(i) / sample_rate - note.start_s;
      const double attack = t >= kAttackS ? 1.0 : 0.5 - 0.5 * std::cos(kPi * t / kAttackS);
      double value = 0.0;
      for (const Partial& p : kPartials) {
        value += p.level * std::exp(-t / p.decay_s) * std::sin(2.0 * kPi * note.freq_hz * p.ratio * t);
      }
      mix[i] += attack * value;
    }
  }
  double max_abs = 0.0;
  for (size_t i = 0; i < count; ++i) {
    // Fade the tail so the last sample is 0 even when a bell is still ringing.
    const double left_s = static_cast<double>(count - 1 - i) / sample_rate;
    if (left_s < kReleaseS) {
      mix[i] *= 0.5 - 0.5 * std::cos(kPi * left_s / kReleaseS);
    }
    max_abs = std::max(max_abs, std::abs(mix[i]));
  }
  std::vector<float> out(count);
  const double gain = max_abs > 0.0 ? kPeak / max_abs : 0.0;
  for (size_t i = 0; i < count; ++i) {
    out[i] = static_cast<float>(mix[i] * gain);
  }
  return out;
}

std::filesystem::path ResolveUnlockSavePath(const std::filesystem::path& user_root, u32 title_id) {
  return platform::ResolveEntryCase(platform::ResolveEntryCase(user_root, "achievements"),
                                    std::format("{:08X}.json", title_id));
}

u64 AchievementManager::GetCurrentFileTime() {
  return WinSystemClock::ToFileTime(WinSystemClock::from_sys(std::chrono::system_clock::now()));
}

void AchievementManager::SetTitleId(u32 title_id) {
  std::lock_guard lock(mutex_);
  title_id_ = title_id;
}

u32 AchievementManager::GetTitleId() const {
  std::lock_guard lock(mutex_);
  return ResolveTitleIdLocked();
}

u32 AchievementManager::ResolveTitleIdLocked() const {
  if (title_id_ != 0) {
    return title_id_;
  }
  if (const XAMState* current_xam = FindCurrentXAM()) {
    const u32 active_id = current_xam->GetTitleID();
    if (active_id != 0) {
      return active_id;
    }
  }
  if (!unlock_save_path_.empty()) {
    const std::string stem = rex::string::PathToUTF8(unlock_save_path_.stem());
    if (auto parsed = ParseTitleIdHex(stem, true)) {
      return *parsed;
    }
  }
  return 0;
}

Result<void> AchievementManager::RegisterAchievement(Achievement info) {
  if (info.id == 0) {
    REXSYS_WARN("Achievement manager: refusing achievement with ID 0");
    return Err(ErrorCategory::kValidation, "achievement ID 0 is reserved");
  }

  std::lock_guard lock(mutex_);
  auto existing = std::find_if(achievements_.begin(), achievements_.end(),
                               [&](const Achievement& current) { return current.id == info.id; });
  if (existing != achievements_.end()) {
    *existing = std::move(info);
  } else {
    achievements_.push_back(std::move(info));
  }
  return Ok();
}

Result<void> AchievementManager::RegisterAchievements(std::span<const Achievement> achievements) {
  if (std::ranges::any_of(achievements, [](const Achievement& info) { return info.id == 0; })) {
    REXSYS_WARN("Achievement manager: refusing a batch with achievement ID 0");
    return Err(ErrorCategory::kValidation, "achievement ID 0 is reserved");
  }

  std::lock_guard lock(mutex_);
  for (const auto& info : achievements) {
    auto existing = std::ranges::find(achievements_, info.id,
                                      [](const Achievement& current) { return current.id; });
    if (existing != achievements_.end()) {
      *existing = info;
    } else {
      achievements_.push_back(info);
    }
  }
  return Ok();
}

void AchievementManager::ReplaceAchievements(std::vector<Achievement> achievements) {
  std::lock_guard lock(mutex_);
  achievements_.clear();
  for (auto& achievement : achievements) {
    if (achievement.id == 0) {
      REXSYS_WARN("Achievement manager: refusing achievement with ID 0");
      continue;
    }
    auto existing =
        std::find_if(achievements_.begin(), achievements_.end(),
                     [&](const Achievement& current) { return current.id == achievement.id; });
    if (existing != achievements_.end()) {
      *existing = std::move(achievement);
    } else {
      achievements_.push_back(std::move(achievement));
    }
  }
  REXSYS_DEBUG("Achievement manager: loaded {} entries", achievements_.size());
}

Result<void> AchievementManager::LoadMetadataFile(const std::filesystem::path& path) {
  try {
    auto table = toml::parse_file(path.string());
    const auto* entries = table["achievements"].as_array();
    if (!entries) {
      return Err(ErrorCategory::kFormat,
                 std::format("{} has no [[achievements]] entries", path.string()));
    }

    size_t loaded = 0;
    for (const auto& node : *entries) {
      const auto* entry = node.as_table();
      if (!entry) {
        continue;
      }

      Achievement info;
      info.id = static_cast<u32>((*entry)["id"].value_or<i64>(0));
      info.label = (*entry)["label"].value_or<std::string>("");
      info.description = (*entry)["description"].value_or<std::string>("");
      info.unachieved_description = (*entry)["unachieved_description"].value_or<std::string>("");
      info.icon_path = (*entry)["icon_path"].value_or<std::string>("");
      info.image_id = static_cast<u32>((*entry)["image_id"].value_or<i64>(0));
      info.gamerscore = static_cast<u32>((*entry)["gamerscore"].value_or<i64>(0));
      info.flags = static_cast<u32>((*entry)["flags"].value_or<i64>(0));
      if (RegisterAchievement(std::move(info))) {
        ++loaded;
      }
    }
    REXSYS_DEBUG("Loaded achievements.toml: {} entries from {}", loaded, path.string());
    return Ok();
  } catch (const toml::parse_error& error) {
    return Err(ErrorCategory::kFormat, error.what());
  }
}

std::vector<Achievement> AchievementManager::ListAchievements() const {
  std::lock_guard lock(mutex_);
  return achievements_;
}

rex::xam::AchievementUnlockResult AchievementManager::UnlockAchievement(
    u32 id, rex::xam::AchievementNotification notification) {
  rex::xam::AchievementEvent event;
  u32 effective_title_id = 0;
  {
    std::lock_guard lock(mutex_);
    auto info = std::find_if(achievements_.begin(), achievements_.end(),
                             [&](const Achievement& current) { return current.id == id; });
    if (info == achievements_.end()) {
      REXSYS_WARN("Achievement manager: ignoring unknown achievement {:08X}", id);
      return rex::xam::AchievementUnlockResult::kUnknownAchievement;
    }

    const u64 filetime = GetCurrentFileTime();
    effective_title_id = ResolveTitleIdLocked();

    UnlockedRecord record;
    record.filetime = filetime;
    record.title_id = effective_title_id;
    record.label = info->label;
    record.description =
        !info->description.empty() ? info->description : info->unachieved_description;
    record.gamerscore = info->gamerscore;
    record.is_secret = IsSecretAchievementFlags(info->flags);
    record.unlocked_at_utc = FormatFileTimeUtcIso8601(filetime);

    auto [it, inserted] = unlocked_achievements_.emplace(id, std::move(record));
    if (!inserted) {
      return rex::xam::AchievementUnlockResult::kAlreadyUnlocked;
    }
    event = {*info};
    event.achievement.unlocked = true;
    event.achievement.unlock_time = filetime;
  }

  REXSYS_INFO("[achievement] unlocked title={:08X} id={} gamerscore={} name=\"{}\"",
              effective_title_id, event.achievement.id, event.achievement.gamerscore,
              event.achievement.label);
  SaveUnlockState();
  if (notification == rex::xam::AchievementNotification::kShow) {
    DispatchCallbacks(notification_callbacks_, event);
    DispatchGlobalAchievementCallback(effective_title_id, event.achievement);
  }
  return rex::xam::AchievementUnlockResult::kUnlocked;
}

bool AchievementManager::IsUnlocked(u32 id) const {
  std::lock_guard lock(mutex_);
  return unlocked_achievements_.contains(id);
}

std::optional<u64> AchievementManager::GetUnlockTime(u32 id) const {
  std::lock_guard lock(mutex_);
  auto it = unlocked_achievements_.find(id);
  if (it == unlocked_achievements_.end()) {
    return std::nullopt;
  }
  return it->second.filetime;
}

ScopeGuard AchievementManager::RegisterNotificationCallback(
    rex::xam::AchievementCallback callback) {
  if (!callback) {
    return ScopeGuard();
  }
  std::lock_guard lock(mutex_);
  const u64 handle = next_listener_handle_++;
  notification_callbacks_.emplace(handle, std::move(callback));
  return ScopeGuard([this, handle] {
    std::lock_guard guard(mutex_);
    notification_callbacks_.erase(handle);
  });
}

void AchievementManager::SetUnlockSavePath(std::filesystem::path path) {
  std::lock_guard lock(mutex_);
  unlock_save_path_ = std::move(path);
  unlocked_achievements_.clear();
}

void AchievementManager::LoadUnlockStateFrom(const std::filesystem::path& user_root, u32 title_id) {
  {
    std::lock_guard lock(mutex_);
    title_id_ = title_id;
    unlock_save_path_ = ResolveUnlockSavePath(user_root, title_id);
    unlocked_achievements_.clear();
  }
  LoadUnlockState();
}

void AchievementManager::LoadUnlockState() {
  std::filesystem::path save_path;
  u32 default_title_id = 0;
  {
    std::lock_guard lock(mutex_);
    save_path = unlock_save_path_;
    default_title_id = ResolveTitleIdLocked();
  }
  if (save_path.empty()) {
    return;
  }

  std::filesystem::path source_path = save_path;
  bool migrated = false;
  if (!std::filesystem::exists(source_path)) {
    if (HasJsonExtension(save_path)) {
      const std::string legacy_name = rex::string::PathToUTF8(save_path.stem()) + ".toml";
      const std::filesystem::path legacy_path =
          platform::ResolveEntryCase(save_path.parent_path(), legacy_name);
      if (std::filesystem::exists(legacy_path)) {
        source_path = legacy_path;
        migrated = true;
      } else {
        return;
      }
    } else {
      return;
    }
  }

  auto file_bytes = rex::platform::ReadHostFile(source_path);
  if (!file_bytes) {
    REXSYS_WARN("Failed to read unlock save {}: {}", rex::string::PathToUTF8(source_path),
                file_bytes.error().message);
    return;
  }

  std::string_view text(reinterpret_cast<const char*>(file_bytes->data()), file_bytes->size());
  if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
      static_cast<unsigned char>(text[1]) == 0xBB &&
      static_cast<unsigned char>(text[2]) == 0xBF) {
    text.remove_prefix(3);
  }

  if (LooksLikeJsonObject(text)) {
    JsonParser parser(text);
    auto root = parser.Parse();
    if (!root || !root->AsObject()) {
      REXSYS_WARN("Failed to parse unlock save JSON {}", rex::string::PathToUTF8(source_path));
      return;
    }

    u32 root_title_id = default_title_id;
    if (const JsonValue* tid = root->Find("title_id")) {
      if (const auto* s = tid->AsString()) {
        if (auto parsed = ParseTitleIdHex(*s, false)) {
          root_title_id = *parsed;
        }
      } else if (auto n = tid->AsU64(); n && *n <= std::numeric_limits<u32>::max()) {
        root_title_id = static_cast<u32>(*n);
      }
    }

    const JsonValue* entries = root->Find("achievements");
    if (!entries || !entries->AsArray()) {
      REXSYS_WARN("Unlock save JSON {} has no achievements array",
                  rex::string::PathToUTF8(source_path));
      return;
    }

    std::lock_guard lock(mutex_);
    if (title_id_ == 0 && root_title_id != 0) {
      title_id_ = root_title_id;
    }
    for (const JsonValue& item : *entries->AsArray()) {
      if (!item.AsObject()) {
        continue;
      }
      const JsonValue* id_val = item.Find("id");
      if (!id_val) {
        continue;
      }
      auto id_u64 = id_val->AsU64();
      if (!id_u64 || *id_u64 == 0 || *id_u64 > std::numeric_limits<u32>::max()) {
        continue;
      }
      const u32 id = static_cast<u32>(*id_u64);

      UnlockedRecord record;
      record.title_id = root_title_id;
      if (const JsonValue* tid = item.Find("title_id")) {
        if (const auto* s = tid->AsString()) {
          if (auto parsed = ParseTitleIdHex(*s, false)) {
            record.title_id = *parsed;
          }
        } else if (auto n = tid->AsU64(); n && *n <= std::numeric_limits<u32>::max()) {
          record.title_id = static_cast<u32>(*n);
        }
      }
      if (const JsonValue* label = item.Find("label"); label && label->AsString()) {
        record.label = *label->AsString();
      }
      if (const JsonValue* desc = item.Find("description"); desc && desc->AsString()) {
        record.description = *desc->AsString();
      }
      if (const JsonValue* gs = item.Find("gamerscore")) {
        if (auto n = gs->AsU64(); n && *n <= std::numeric_limits<u32>::max()) {
          record.gamerscore = static_cast<u32>(*n);
        }
      }
      if (const JsonValue* secret = item.Find("is_secret"); secret && secret->AsBool()) {
        record.is_secret = *secret->AsBool();
      }
      if (const JsonValue* utc = item.Find("unlocked_at_utc"); utc && utc->AsString()) {
        record.unlocked_at_utc = *utc->AsString();
      }
      if (const JsonValue* ft = item.Find("unlocked_at_filetime")) {
        if (auto n = ft->AsU64(); n && *n != 0) {
          record.filetime = *n;
        }
      }
      if (record.filetime == 0 && !record.unlocked_at_utc.empty()) {
        if (auto parsed_ft = ParseUtcIso8601ToFileTime(record.unlocked_at_utc)) {
          record.filetime = *parsed_ft;
        }
      }
      if (record.filetime == 0) {
        record.filetime = GetCurrentFileTime();
      }
      if (record.unlocked_at_utc.empty()) {
        record.unlocked_at_utc = FormatFileTimeUtcIso8601(record.filetime);
      }
      unlocked_achievements_.emplace(id, std::move(record));
    }

    if (!unlocked_achievements_.empty()) {
      REXSYS_DEBUG("Loaded {} persisted unlocks from {}", unlocked_achievements_.size(),
                   rex::string::PathToUTF8(source_path));
    }
    return;
  }

  // Legacy TOML fallback (migrates automatically when save_path is .json).
  try {
    auto table = toml::parse(text, source_path.string());
    std::lock_guard lock(mutex_);
    if (const auto* unlocked = table["unlocked"].as_table()) {
      for (const auto& [key, value] : *unlocked) {
        const u32 id = static_cast<u32>(std::stoul(std::string(key.str())));
        u64 filetime = 0;
        if (const auto* entry = value.as_table()) {
          filetime = static_cast<u64>((*entry)["filetime"].value_or<i64>(0));
        }
        UnlockedRecord record;
        record.filetime = filetime != 0 ? filetime : GetCurrentFileTime();
        record.title_id = default_title_id;
        record.unlocked_at_utc = FormatFileTimeUtcIso8601(record.filetime);
        unlocked_achievements_.emplace(id, std::move(record));
      }
    } else if (const auto* unlocked_ids = table["unlocked"].as_array()) {
      migrated = true;
      const u64 now = GetCurrentFileTime();
      for (const auto& node : *unlocked_ids) {
        if (auto value = node.value<i64>()) {
          const u32 id = static_cast<u32>(*value);
          if (id != 0) {
            UnlockedRecord record;
            record.filetime = now;
            record.title_id = default_title_id;
            record.unlocked_at_utc = FormatFileTimeUtcIso8601(now);
            unlocked_achievements_.emplace(id, std::move(record));
          }
        }
      }
    }
    if (!unlocked_achievements_.empty()) {
      REXSYS_DEBUG("Loaded {} legacy persisted unlocks from {}", unlocked_achievements_.size(),
                   rex::string::PathToUTF8(source_path));
    }
  } catch (const std::exception& error) {
    REXSYS_WARN("Failed to parse unlock save {}: {}", rex::string::PathToUTF8(source_path),
                error.what());
    return;
  }

  if (migrated || HasJsonExtension(save_path)) {
    REXSYS_DEBUG("Migrating legacy achievement save format to {}",
                 rex::string::PathToUTF8(save_path));
    SaveUnlockState();
  }
}

void AchievementManager::SaveUnlockState() const {
  std::lock_guard save_lock(save_mutex_);

  std::filesystem::path save_path;
  u32 effective_title_id = 0;
  std::vector<std::pair<u32, UnlockedRecord>> entries;
  {
    std::lock_guard lock(mutex_);
    save_path = unlock_save_path_;
    effective_title_id = ResolveTitleIdLocked();
    entries.reserve(unlocked_achievements_.size());
    for (const auto& [id, stored] : unlocked_achievements_) {
      UnlockedRecord enriched = stored;
      if (enriched.title_id == 0) {
        enriched.title_id = effective_title_id;
      }
      auto catalog_it =
          std::find_if(achievements_.begin(), achievements_.end(),
                       [id](const Achievement& current) { return current.id == id; });
      if (catalog_it != achievements_.end()) {
        if (enriched.label.empty()) {
          enriched.label = catalog_it->label;
        }
        if (enriched.description.empty()) {
          enriched.description = !catalog_it->description.empty()
                                     ? catalog_it->description
                                     : catalog_it->unachieved_description;
        }
        if (enriched.gamerscore == 0) {
          enriched.gamerscore = catalog_it->gamerscore;
        }
        if (!enriched.is_secret && IsSecretAchievementFlags(catalog_it->flags)) {
          enriched.is_secret = true;
        }
      }
      if (enriched.unlocked_at_utc.empty() && enriched.filetime != 0) {
        enriched.unlocked_at_utc = FormatFileTimeUtcIso8601(enriched.filetime);
      }
      entries.emplace_back(id, std::move(enriched));
    }
  }
  if (save_path.empty()) {
    return;
  }

  std::sort(entries.begin(), entries.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });

  std::string content;
  content.reserve(128 + entries.size() * 256);
  content += "{\n";
  content += "  \"schema_version\": 1,\n";
  content += "  \"title_id\": ";
  AppendJsonEscapedString(content, FormatTitleIdHex(effective_title_id));
  content += ",\n";
  content += "  \"achievements\": [";
  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& [id, rec] = entries[i];
    if (i == 0) {
      content += "\n";
    } else {
      content += ",\n";
    }
    const u32 item_title_id = rec.title_id != 0 ? rec.title_id : effective_title_id;
    content += "    {\n";
    content += std::format("      \"id\": {},\n", id);
    content += "      \"title_id\": ";
    AppendJsonEscapedString(content, FormatTitleIdHex(item_title_id));
    content += ",\n";
    content += "      \"label\": ";
    AppendJsonEscapedString(content, rec.label);
    content += ",\n";
    content += "      \"description\": ";
    AppendJsonEscapedString(content, rec.description);
    content += ",\n";
    content += std::format("      \"gamerscore\": {},\n", rec.gamerscore);
    content += "      \"unlocked_at_utc\": ";
    AppendJsonEscapedString(content, rec.unlocked_at_utc);
    content += ",\n";
    content += std::format("      \"unlocked_at_filetime\": {},\n", rec.filetime);
    content += std::format("      \"is_secret\": {}\n", rec.is_secret ? "true" : "false");
    content += "    }";
  }
  if (!entries.empty()) {
    content += "\n  ";
  }
  content += "]\n";
  content += "}\n";

  auto written = rex::platform::WriteHostFile(
      save_path, std::span(reinterpret_cast<const u8*>(content.data()), content.size()));
  if (!written) {
    REXSYS_WARN("Achievement save: {}", written.error().message);
  }
}

void AchievementManager::DispatchCallbacks(
    const std::unordered_map<u64, rex::xam::AchievementCallback>& callbacks,
    const rex::xam::AchievementEvent& event) const {
  std::vector<rex::xam::AchievementCallback> snapshot;
  {
    std::lock_guard lock(mutex_);
    snapshot.reserve(callbacks.size());
    for (const auto& [handle, callback] : callbacks) {
      (void)handle;
      snapshot.push_back(callback);
    }
  }
  for (const auto& callback : snapshot) {
    callback(event);
  }
}

}  // namespace rex::xam
