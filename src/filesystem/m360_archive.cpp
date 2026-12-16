// SPDX-License-Identifier: 0BSD
/**
 * @file        filesystem/m360_archive.cpp
 * @brief       Clean-room .m360 archive parser and positional pread() reader
 *
 * @license     0BSD / BSD 3-Clause License
 */

#include "filesystem/m360_archive.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/logging/log_category.h>
#include <rex/string/text.h>

#if defined(__APPLE__) || defined(__unix__)
#include <sys/stat.h>
#endif

#if defined(__APPLE__)
#include <compression.h>
// Autolink the system libcompression into every target that links these objects (some test
// targets take $<TARGET_OBJECTS:...> directly, so a CMake link dependency would not propagate).
__asm__(".linker_option \"-lcompression\"");
#endif

namespace rex::filesystem {

namespace {

constexpr std::array<u8, 4> kM360Magic = {'M', '3', '6', '0'};
constexpr size_t kMaxJsonDepth = 32;
constexpr size_t kThreadScratchRetainBytes = 256u * 1024u;
constexpr size_t kArchiveCachePruneThreshold = 32u;
constexpr size_t kTocCacheMaxEntries = 4u;
constexpr u64 kTocCacheMaxRawBytes = 2ull * 1024ull * 1024ull;

struct ThreadScratch {
  std::unique_ptr<u8[]> compressed;
  size_t compressed_cap = 0;
  std::unique_ptr<u8[]> decoded;
  size_t decoded_cap = 0;
};

ThreadScratch& GetThreadScratch() {
  thread_local ThreadScratch scratch;
  return scratch;
}

struct FileStamp {
  u64 size = 0;
  i64 mtime_ns = 0;
  u64 dev = 0;
  u64 ino = 0;

  bool operator==(const FileStamp&) const = default;
};

struct FileIdentity {
  std::string canonical_path;
  FileStamp stamp;
  bool exists = false;
  bool is_regular = false;
  std::string stat_error;
};

FileIdentity StatFileIdentity(const std::filesystem::path& path) {
  FileIdentity id;
#if defined(__APPLE__) || defined(__unix__)
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
    const int err = errno;
    if (err == ENOENT || err == ENOTDIR) {
      return id;
    }
    id.stat_error = std::strerror(err);
    return id;
  }
  id.exists = true;
  id.is_regular = S_ISREG(st.st_mode);
  if (!id.is_regular) {
    return id;
  }
  id.stamp.size = static_cast<u64>(st.st_size);
#if defined(__APPLE__)
  id.stamp.mtime_ns = static_cast<i64>(st.st_mtimespec.tv_sec) * 1'000'000'000LL +
                      static_cast<i64>(st.st_mtimespec.tv_nsec);
#else
  id.stamp.mtime_ns =
      static_cast<i64>(st.st_mtim.tv_sec) * 1'000'000'000LL + static_cast<i64>(st.st_mtim.tv_nsec);
#endif
  id.stamp.dev = static_cast<u64>(st.st_dev);
  id.stamp.ino = static_cast<u64>(st.st_ino);
#else
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return id;
  }
  id.exists = true;
  id.is_regular = std::filesystem::is_regular_file(path, ec);
  if (!id.is_regular) {
    return id;
  }
  const u64 sz = std::filesystem::file_size(path, ec);
  if (ec) {
    id.stat_error = ec.message();
    return id;
  }
  const auto mtime = std::filesystem::last_write_time(path, ec);
  if (ec) {
    id.stat_error = ec.message();
    return id;
  }
  id.stamp.size = sz;
  id.stamp.mtime_ns = static_cast<i64>(mtime.time_since_epoch().count());
#endif
  std::error_code canon_ec;
  std::filesystem::path canon = std::filesystem::canonical(path, canon_ec);
  if (canon_ec) {
    canon = std::filesystem::weakly_canonical(path, canon_ec);
    if (canon_ec) {
      canon = path.lexically_normal();
    }
  }
  id.canonical_path = string::PathToUTF8(canon);
  return id;
}

struct CachedArchiveEntry {
  FileStamp stamp;
  std::weak_ptr<M360Archive> archive;
};

struct CachedTocEntry {
  std::string canonical_path;
  FileStamp stamp;
  std::shared_ptr<const M360Archive::ParsedToc> toc;
  u64 lru_stamp = 0;
};

struct ArchiveCache {
  std::mutex mutex;
  std::unordered_map<std::string, CachedArchiveEntry> by_path;
  std::vector<CachedTocEntry> toc_lru;
  u64 toc_clock = 0;
  M360OpenCacheStats stats{};
};

ArchiveCache& GetArchiveCache() {
  static auto* cache = new ArchiveCache();
  return *cache;
}

struct ArchiveCacheLookup {
  std::shared_ptr<M360Archive> live;
  std::shared_ptr<const M360Archive::ParsedToc> toc;
};

ArchiveCacheLookup LookupArchiveOrTocCache(const std::string& canonical_path,
                                           const FileStamp& stamp, bool count_live_hit) {
  ArchiveCache& cache = GetArchiveCache();
  std::lock_guard lock(cache.mutex);
  if (const auto it = cache.by_path.find(canonical_path);
      it != cache.by_path.end() && it->second.stamp == stamp) {
    if (auto live = it->second.archive.lock()) {
      if (count_live_hit) {
        ++cache.stats.live_hits;
      }
      return {std::move(live), nullptr};
    }
  }
  for (CachedTocEntry& entry : cache.toc_lru) {
    if (entry.canonical_path == canonical_path && entry.stamp == stamp) {
      entry.lru_stamp = ++cache.toc_clock;
      return {nullptr, entry.toc};
    }
  }
  return {};
}

bool HasCachedArchiveOrToc(const std::filesystem::path& path) {
  const FileIdentity id = StatFileIdentity(path);
  if (!id.exists || !id.is_regular || !id.stat_error.empty()) {
    return false;
  }
  const ArchiveCacheLookup found = LookupArchiveOrTocCache(id.canonical_path, id.stamp, false);
  return found.live != nullptr || found.toc != nullptr;
}

std::pair<std::shared_ptr<M360Archive>, bool> StoreOrReuseArchiveCache(
    const std::string& canonical_path, const FileStamp& stamp,
    std::shared_ptr<M360Archive> fresh, std::shared_ptr<const M360Archive::ParsedToc> toc,
    bool from_toc_cache) {
  ArchiveCache& cache = GetArchiveCache();
  std::lock_guard lock(cache.mutex);
  if (const auto it = cache.by_path.find(canonical_path);
      it != cache.by_path.end() && it->second.stamp == stamp) {
    if (auto existing = it->second.archive.lock()) {
      ++cache.stats.live_hits;
      return {std::move(existing), false};
    }
  }
  cache.by_path[canonical_path] = CachedArchiveEntry{stamp, fresh};
  if (cache.by_path.size() > kArchiveCachePruneThreshold) {
    std::erase_if(cache.by_path, [](const auto& kv) { return kv.second.archive.expired(); });
  }
  if (toc && toc->metadata.toc_size <= kTocCacheMaxRawBytes) {
    bool updated = false;
    for (CachedTocEntry& entry : cache.toc_lru) {
      if (entry.canonical_path == canonical_path) {
        entry.stamp = stamp;
        entry.toc = toc;
        entry.lru_stamp = ++cache.toc_clock;
        updated = true;
        break;
      }
    }
    if (!updated) {
      if (cache.toc_lru.size() >= kTocCacheMaxEntries) {
        auto victim = std::ranges::min_element(
            cache.toc_lru, {}, [](const CachedTocEntry& e) { return e.lru_stamp; });
        *victim = CachedTocEntry{canonical_path, stamp, std::move(toc), ++cache.toc_clock};
      } else {
        cache.toc_lru.push_back(
            CachedTocEntry{canonical_path, stamp, std::move(toc), ++cache.toc_clock});
      }
    }
  }
  if (from_toc_cache) {
    ++cache.stats.toc_hits;
    return {std::move(fresh), false};
  }
  ++cache.stats.cold_parses;
  return {std::move(fresh), true};
}

u16 LoadLE16(const u8* p) {
  return static_cast<u16>(p[0]) | (static_cast<u16>(p[1]) << 8);
}

u32 LoadLE32(const u8* p) {
  return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16) |
         (static_cast<u32>(p[3]) << 24);
}

u64 LoadLE64(const u8* p) {
  return static_cast<u64>(LoadLE32(p)) | (static_cast<u64>(LoadLE32(p + 4)) << 32);
}

const std::array<u32, 256>& CRC32Table() {
  static const std::array<u32, 256> table = [] {
    std::array<u32, 256> t{};
    for (u32 i = 0; i < 256; ++i) {
      u32 c = i;
      for (int bit = 0; bit < 8; ++bit) {
        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      t[i] = c;
    }
    return t;
  }();
  return table;
}

bool ValidateNormalizedEntryPath(std::string_view path) {
  if (path.empty() || path.front() == '/' || path.back() == '/') {
    return false;
  }
  size_t pos = 0;
  while (pos < path.size()) {
    const size_t slash = path.find('/', pos);
    const std::string_view part =
        slash == std::string_view::npos ? path.substr(pos) : path.substr(pos, slash - pos);
    if (part.empty() || part == "." || part == "..") {
      return false;
    }
    for (const char ch : part) {
      if (ch == '\\' || ch == '\0') {
        return false;
      }
    }
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1;
  }
  return true;
}

// Newer versions count as recognized so Open() can explain that an upgrade is needed.
bool IsRecognizedVersion(u16 version) { return version >= kM360Version; }

Error ForwardCompatError(std::string what) {
  return BuildError(FileSystemError::kUnsupported,
                    std::format("{} requires a newer version of Metal360", what));
}

// Clean-room minimal RFC 8259 JSON DOM for .m360 TOC parsing.
struct JsonValue;
using JsonArray = std::vector<JsonValue>;
using JsonObject = std::vector<std::pair<std::string, JsonValue>>;

struct JsonValue {
  std::variant<std::nullptr_t, bool, u64, i64, double, std::string, JsonArray, JsonObject> data;

  const JsonObject* AsObject() const { return std::get_if<JsonObject>(&data); }
  const JsonArray* AsArray() const { return std::get_if<JsonArray>(&data); }
  const std::string* AsString() const { return std::get_if<std::string>(&data); }

  std::optional<u64> AsU64() const {
    if (const auto* v = std::get_if<u64>(&data)) {
      return *v;
    }
    if (const auto* v = std::get_if<i64>(&data); v && *v >= 0) {
      return static_cast<u64>(*v);
    }
    return std::nullopt;
  }

  const JsonValue* Find(std::string_view key) const {
    const JsonObject* obj = AsObject();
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

std::optional<u32> ParseCrc32Field(const JsonValue& v) {
  if (const auto n = v.AsU64()) {
    return *n <= 0xFFFFFFFFull ? std::optional<u32>(static_cast<u32>(*n)) : std::nullopt;
  }
  const std::string* s = v.AsString();
  if (!s || s->size() != 8) {
    return std::nullopt;
  }
  u32 out = 0;
  const auto [end, ec] = std::from_chars(s->data(), s->data() + 8, out, 16);
  return ec == std::errc() && end == s->data() + 8 ? std::optional<u32>(out) : std::nullopt;
}

class JsonParser {
 public:
  explicit JsonParser(std::string_view input) : input_(input) {}

  Result<JsonValue> Parse() {
    SkipWhitespace();
    REX_TRY(JsonValue root, ParseValue(0));
    SkipWhitespace();
    if (pos_ != input_.size()) {
      return Fail("trailing characters after JSON TOC");
    }
    return root;
  }

 private:
  static Result<JsonValue> Fail(std::string message) {
    return Err<JsonValue>(BuildError(FileSystemError::kCorrupt, std::move(message)));
  }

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

  static void AppendUTF8(std::string& out, u32 codepoint) {
    if (codepoint <= 0x7Fu) {
      out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FFu) {
      out.push_back(static_cast<char>(0xC0u | (codepoint >> 6)));
      out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else if (codepoint <= 0xFFFFu) {
      out.push_back(static_cast<char>(0xE0u | (codepoint >> 12)));
      out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else if (codepoint <= 0x10FFFFu) {
      out.push_back(static_cast<char>(0xF0u | (codepoint >> 18)));
      out.push_back(static_cast<char>(0x80u | ((codepoint >> 12) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    }
  }

  std::optional<u16> ParseHex4() {
    if (pos_ + 4 > input_.size()) {
      return std::nullopt;
    }
    u16 value = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = input_[pos_++];
      u16 digit = 0;
      if (c >= '0' && c <= '9') {
        digit = static_cast<u16>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        digit = static_cast<u16>(10 + (c - 'a'));
      } else if (c >= 'A' && c <= 'F') {
        digit = static_cast<u16>(10 + (c - 'A'));
      } else {
        return std::nullopt;
      }
      value = static_cast<u16>((value << 4) | digit);
    }
    return value;
  }

  Result<std::string> ParseString() {
    if (pos_ >= input_.size() || input_[pos_] != '"') {
      return Err<std::string>(BuildError(FileSystemError::kCorrupt, "expected JSON string"));
    }
    ++pos_;
    std::string out;
    while (pos_ < input_.size()) {
      const char c = input_[pos_++];
      if (c == '"') {
        return out;
      }
      if (static_cast<unsigned char>(c) < 0x20u) {
        return Err<std::string>(
            BuildError(FileSystemError::kCorrupt, "unescaped control character in JSON string"));
      }
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (pos_ >= input_.size()) {
        return Err<std::string>(
            BuildError(FileSystemError::kCorrupt, "truncated escape in JSON string"));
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
          const auto code = ParseHex4();
          if (!code) {
            return Err<std::string>(
                BuildError(FileSystemError::kCorrupt, "invalid \\u escape in JSON string"));
          }
          u32 cp = *code;
          if (cp >= 0xD800u && cp <= 0xDBFFu) {
            if (pos_ + 2 > input_.size() || input_[pos_] != '\\' || input_[pos_ + 1] != 'u') {
              return Err<std::string>(
                  BuildError(FileSystemError::kCorrupt, "unpaired high surrogate in JSON string"));
            }
            pos_ += 2;
            const auto low = ParseHex4();
            if (!low || *low < 0xDC00u || *low > 0xDFFFu) {
              return Err<std::string>(
                  BuildError(FileSystemError::kCorrupt, "invalid low surrogate in JSON string"));
            }
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (*low - 0xDC00u));
          } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            return Err<std::string>(
                BuildError(FileSystemError::kCorrupt, "unexpected low surrogate in JSON string"));
          }
          AppendUTF8(out, cp);
          break;
        }
        default:
          return Err<std::string>(
              BuildError(FileSystemError::kCorrupt, "unknown escape in JSON string"));
      }
    }
    return Err<std::string>(BuildError(FileSystemError::kCorrupt, "unterminated JSON string"));
  }

  Result<JsonValue> ParseNumber() {
    const size_t start = pos_;
    bool negative = false;
    if (pos_ < input_.size() && input_[pos_] == '-') {
      negative = true;
      ++pos_;
    }
    if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
      return Fail("invalid JSON number");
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
        return Fail("invalid JSON fraction");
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
        return Fail("invalid JSON exponent");
      }
      while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
        ++pos_;
      }
    }
    const std::string_view token = input_.substr(start, pos_ - start);
    if (is_float) {
      const std::string copy(token);
      char* end = nullptr;
      const double value = std::strtod(copy.c_str(), &end);
      if (end != copy.c_str() + copy.size()) {
        return Fail("out-of-range JSON float");
      }
      return JsonValue{value};
    }
    if (negative) {
      i64 value = 0;
      const auto res = std::from_chars(token.data(), token.data() + token.size(), value);
      if (res.ec != std::errc{} || res.ptr != token.data() + token.size()) {
        return Fail("out-of-range JSON signed integer");
      }
      return JsonValue{value};
    }
    u64 value = 0;
    const auto res = std::from_chars(token.data(), token.data() + token.size(), value);
    if (res.ec != std::errc{} || res.ptr != token.data() + token.size()) {
      return Fail("out-of-range JSON unsigned integer");
    }
    return JsonValue{value};
  }

  Result<JsonValue> ParseValue(size_t depth) {
    if (depth > kMaxJsonDepth) {
      return Fail("JSON TOC exceeds maximum nesting depth");
    }
    SkipWhitespace();
    if (pos_ >= input_.size()) {
      return Fail("unexpected end of JSON TOC");
    }
    const char c = input_[pos_];
    if (c == '{') {
      ++pos_;
      JsonObject obj;
      SkipWhitespace();
      if (pos_ < input_.size() && input_[pos_] == '}') {
        ++pos_;
        return JsonValue{std::move(obj)};
      }
      while (true) {
        SkipWhitespace();
        REX_TRY(std::string key, ParseString());
        SkipWhitespace();
        if (pos_ >= input_.size() || input_[pos_] != ':') {
          return Fail("expected ':' in JSON object");
        }
        ++pos_;
        REX_TRY(JsonValue val, ParseValue(depth + 1));
        obj.emplace_back(std::move(key), std::move(val));
        SkipWhitespace();
        if (pos_ >= input_.size()) {
          return Fail("unterminated JSON object");
        }
        if (input_[pos_] == '}') {
          ++pos_;
          return JsonValue{std::move(obj)};
        }
        if (input_[pos_] != ',') {
          return Fail("expected ',' or '}' in JSON object");
        }
        ++pos_;
      }
    }
    if (c == '[') {
      ++pos_;
      JsonArray arr;
      SkipWhitespace();
      if (pos_ < input_.size() && input_[pos_] == ']') {
        ++pos_;
        return JsonValue{std::move(arr)};
      }
      while (true) {
        REX_TRY(JsonValue val, ParseValue(depth + 1));
        arr.push_back(std::move(val));
        SkipWhitespace();
        if (pos_ >= input_.size()) {
          return Fail("unterminated JSON array");
        }
        if (input_[pos_] == ']') {
          ++pos_;
          return JsonValue{std::move(arr)};
        }
        if (input_[pos_] != ',') {
          return Fail("expected ',' or ']' in JSON array");
        }
        ++pos_;
      }
    }
    if (c == '"') {
      REX_TRY(std::string s, ParseString());
      return JsonValue{std::move(s)};
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return ParseNumber();
    }
    if (input_.substr(pos_).starts_with("true")) {
      pos_ += 4;
      return JsonValue{true};
    }
    if (input_.substr(pos_).starts_with("false")) {
      pos_ += 5;
      return JsonValue{false};
    }
    if (input_.substr(pos_).starts_with("null")) {
      pos_ += 4;
      return JsonValue{nullptr};
    }
    return Fail("unexpected token in JSON TOC");
  }

  std::string_view input_;
  size_t pos_ = 0;
};

}  // namespace

std::optional<size_t> M360DecodeLZ4Block(std::span<const u8> src, std::span<u8> dst) {
  // Clean-room LZ4 block decoder from the public format description: sequences of
  // [token][literal-len ext][literals][u16 LE offset][match-len ext]; the last has no match.
  const size_t n = src.size();
  const size_t cap = dst.size();
  size_t ip = 0;
  size_t op = 0;
  const auto read_len = [&](size_t len) -> std::optional<size_t> {
    if (len != 15) {
      return len;
    }
    u8 b = 0;
    do {
      if (ip >= n) {
        return std::nullopt;
      }
      b = src[ip++];
      len += b;
    } while (b == 255);
    return len;
  };
  while (true) {
    if (ip >= n) {
      return std::nullopt;
    }
    const u8 token = src[ip++];
    const auto lit = read_len(token >> 4);
    if (!lit || *lit > n - ip || *lit > cap - op) {
      return std::nullopt;
    }
    std::memcpy(dst.data() + op, src.data() + ip, *lit);
    ip += *lit;
    op += *lit;
    if (ip == n) {
      return op;
    }
    if (n - ip < 2) {
      return std::nullopt;
    }
    const size_t offset = static_cast<size_t>(src[ip]) | (static_cast<size_t>(src[ip + 1]) << 8);
    ip += 2;
    const auto ml = read_len(token & 15u);
    if (offset == 0 || offset > op || !ml || *ml + 4 > cap - op) {
      return std::nullopt;
    }
    const size_t match = *ml + 4;
    u8* d = dst.data() + op;
    const u8* m = d - offset;
    if (offset >= match) {
      std::memcpy(d, m, match);
    } else {
      for (size_t i = 0; i < match; ++i) {
        d[i] = m[i];  // overlapping copy repeats the last `offset` bytes
      }
    }
    op += match;
  }
}

M360Archive::M360Archive(Key, std::unique_ptr<HostFile> file, std::shared_ptr<const ParsedToc> toc)
    : file_(std::move(file)),
      toc_(std::move(toc)),
      block_table_ptrs_(toc_->entries.empty()
                            ? nullptr
                            : std::make_unique<std::atomic<const BlockTable*>[]>(
                                  toc_->entries.size())) {
  for (size_t i = 0; i < toc_->entries.size(); ++i) {
    block_table_ptrs_[i].store(nullptr, std::memory_order_relaxed);
  }
}

M360OpenCacheStats M360Archive::GetOpenCacheStats() {
  ArchiveCache& cache = GetArchiveCache();
  std::lock_guard lock(cache.mutex);
  return cache.stats;
}

u32 M360Archive::ComputeCRC32(std::span<const u8> data) {
  const auto& table = CRC32Table();
  u32 crc = 0xFFFFFFFFu;
  for (const u8 byte : data) {
    crc = table[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

bool M360Archive::IsM360File(const std::filesystem::path& path) {
  if (HasCachedArchiveOrToc(path)) {
    return true;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec)) {
    return false;
  }
  auto opened = HostFile::OpenExisting(path, Access::kReadData);
  if (!opened) {
    return false;
  }
  std::array<u8, 8> prefix{};
  auto read = (*opened)->Read(0, prefix);
  if (!read || *read < prefix.size()) {
    return false;
  }
  return std::memcmp(prefix.data(), kM360Magic.data(), kM360Magic.size()) == 0 &&
         IsRecognizedVersion(LoadLE16(prefix.data() + 4));
}

std::vector<std::filesystem::path> M360Archive::FindSidecarLayers(
    const std::filesystem::path& base_path) {
  std::vector<std::filesystem::path> layers;
  std::error_code ec;
  const std::filesystem::path parent = base_path.parent_path();
  if (parent.empty() || !std::filesystem::is_directory(parent, ec)) {
    return layers;
  }
  const std::string base_name = string::PathToUTF8(base_path.filename());
  const std::string stem = string::PathToUTF8(base_path.stem());
  if (stem.empty()) {
    return layers;
  }
  const std::string dash_prefix = stem + "-";
  const std::string dot_prefix = stem + ".";

  for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
    std::error_code entry_ec;
    if (!entry.is_regular_file(entry_ec)) {
      continue;
    }
    const std::string name = string::PathToUTF8(entry.path().filename());
    if (name.empty() || name[0] == '.' || string::utf8_equal_case(name, base_name)) {
      continue;
    }
    if (name.size() <= 5 ||
        !string::utf8_equal_case(std::string_view(name).substr(name.size() - 5), ".m360")) {
      continue;
    }
    if (string::utf8_starts_with_case(name, dash_prefix) ||
        string::utf8_starts_with_case(name, dot_prefix)) {
      layers.push_back(entry.path());
    }
  }

  std::ranges::sort(layers, [](const std::filesystem::path& a, const std::filesystem::path& b) {
    const std::string sa = string::PathToUTF8(a.filename());
    const std::string sb = string::PathToUTF8(b.filename());
    std::string la = sa;
    std::string lb = sb;
    std::ranges::transform(la, la.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::ranges::transform(lb, lb.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (la != lb) {
      return la < lb;
    }
    return sa < sb;
  });
  return layers;
}

Result<std::shared_ptr<M360Archive>> M360Archive::Open(const std::filesystem::path& path) {
  const std::string utf8_path = string::PathToUTF8(path);
  const auto corrupt = [&](std::string detail) {
    REXFS_ERROR("M360 archive '{}' invalid: {}", utf8_path, detail);
    return Err<std::shared_ptr<M360Archive>>(
        BuildError(FileSystemError::kCorrupt, std::format("M360 '{}': {}", utf8_path, detail)));
  };

  const FileIdentity id = StatFileIdentity(path);
  if (!id.stat_error.empty()) {
    return Err<std::shared_ptr<M360Archive>>(BuildError(
        FileSystemError::kIO, std::format("cannot stat M360 '{}', {}", utf8_path, id.stat_error)));
  }
  if (!id.exists) {
    return Err<std::shared_ptr<M360Archive>>(
        BuildError(FileSystemError::kNotFound, std::format("M360 '{}' does not exist", utf8_path)));
  }
  if (!id.is_regular) {
    return corrupt("not a regular file");
  }
  const u64 actual_size = id.stamp.size;
  if (actual_size < kM360HeaderSize) {
    return corrupt(std::format("file too small ({} bytes, minimum {})", actual_size, kM360HeaderSize));
  }
  const ArchiveCacheLookup cached = LookupArchiveOrTocCache(id.canonical_path, id.stamp, true);
  if (cached.live) {
    REXFS_DEBUG("reused cached M360 '{}' ({} entries, {} bytes)", utf8_path,
                cached.live->GetEntries().size(), cached.live->GetTotalSize());
    return cached.live;
  }

  REX_TRY(std::unique_ptr<HostFile> file, HostFile::OpenExisting(path, Access::kReadData));

  if (cached.toc) {
    auto fresh = std::make_shared<M360Archive>(Key{}, std::move(file), cached.toc);
    auto [shared, inserted] =
        StoreOrReuseArchiveCache(id.canonical_path, id.stamp, std::move(fresh), cached.toc, true);
    (void)inserted;
    REXFS_DEBUG("reused cached M360 TOC '{}' ({} entries, {} bytes)", utf8_path,
                shared->GetEntries().size(), shared->GetTotalSize());
    return shared;
  }

  std::array<u8, kM360HeaderSize> header{};
  {
    size_t got = 0;
    while (got < header.size()) {
      REX_TRY(size_t n, file->Read(got, std::span<u8>(header).subspan(got)));
      if (n == 0) {
        return corrupt("unexpected EOF reading 64-byte header");
      }
      got += n;
    }
  }

  if (std::memcmp(header.data(), kM360Magic.data(), kM360Magic.size()) != 0) {
    return corrupt("bad magic (expected 'M360')");
  }
  const u16 version = LoadLE16(header.data() + 4);
  const u16 flags = LoadLE16(header.data() + 6);
  if (version > kM360Version) {
    return Err<std::shared_ptr<M360Archive>>(
        ForwardCompatError(std::format("M360 archive version {}", version)));
  }
  if (version != kM360Version) {
    return corrupt(std::format("unsupported version {} (expected {})", version, kM360Version));
  }
  if (flags != 0) {
    return corrupt(std::format("unsupported header flags {:#x}", flags));
  }

  const u64 toc_offset = LoadLE64(header.data() + 8);
  const u64 toc_size = LoadLE64(header.data() + 16);
  const u32 toc_crc32 = LoadLE32(header.data() + 24);
  const u32 payload_align = LoadLE32(header.data() + 28);
  const u64 total_size = LoadLE64(header.data() + 32);

  if (payload_align == 0 || !std::has_single_bit(payload_align)) {
    return corrupt(std::format("invalid payload_align {} (must be power of two)", payload_align));
  }
  // Reject any truncated file (actual_size < total_size). Trailing bytes past total_size are
  // tolerated so a crash mid tail-append merge leaves the previous header+TOC intact.
  if (actual_size < total_size) {
    return corrupt(std::format(
        "truncated archive: header expects {} bytes, file has {} bytes (incomplete download?)",
        total_size, actual_size));
  }
  if (toc_offset < kM360HeaderSize || toc_offset > total_size) {
    return corrupt(std::format("toc_offset {} out of bounds (total_size {})", toc_offset, total_size));
  }
  if (toc_size == 0 || toc_size > kM360MaxTocSize) {
    return corrupt(std::format("invalid toc_size {} (must be 1..{})", toc_size, kM360MaxTocSize));
  }
  if (toc_size > total_size - toc_offset || toc_offset + toc_size != total_size) {
    return corrupt(std::format("toc_offset ({}) + toc_size ({}) does not equal total_size ({})",
                               toc_offset, toc_size, total_size));
  }

  std::vector<u8> toc_bytes(static_cast<size_t>(toc_size));
  {
    size_t got = 0;
    while (got < toc_bytes.size()) {
      REX_TRY(size_t n,
              file->Read(toc_offset + got, std::span<u8>(toc_bytes).subspan(got)));
      if (n == 0) {
        return corrupt("unexpected EOF reading TOC");
      }
      got += n;
    }
  }

  const u32 actual_crc32 = ComputeCRC32(toc_bytes);
  if (actual_crc32 != toc_crc32) {
    return corrupt(std::format("TOC CRC32 mismatch: expected {:#010x}, computed {:#010x}",
                               toc_crc32, actual_crc32));
  }

  const std::string_view toc_text(reinterpret_cast<const char*>(toc_bytes.data()), toc_bytes.size());
  JsonParser parser(toc_text);
  auto parsed = parser.Parse();
  if (!parsed) {
    return corrupt(std::format("TOC JSON parse error: {}", parsed.error().message));
  }

  const JsonValue& root = *parsed;
  if (!root.AsObject()) {
    return corrupt("TOC root must be a JSON object");
  }

  const JsonValue* toc_version_val = root.Find("version");
  const auto toc_version = toc_version_val ? toc_version_val->AsU64() : std::nullopt;
  if (!toc_version || *toc_version != version) {
    return corrupt(std::format("TOC missing or mismatched 'version' (header says {})", version));
  }

  M360Metadata meta;
  meta.version = static_cast<u32>(*toc_version);
  meta.payload_align = payload_align;
  meta.total_size = total_size;
  meta.toc_offset = toc_offset;
  meta.toc_size = toc_size;
  meta.toc_crc32 = toc_crc32;

  if (const auto* v = root.Find("game_id"); v && v->AsString()) {
    meta.game_id = *v->AsString();
  }
  if (const auto* v = root.Find("title_id"); v && v->AsString()) {
    meta.title_id = *v->AsString();
  }
  if (const auto* v = root.Find("display_name"); v && v->AsString()) {
    meta.display_name = *v->AsString();
  }
  if (const auto* v = root.Find("update_label"); v && v->AsString()) {
    meta.update_label = *v->AsString();
  }
  if (const auto* v = root.Find("disc_count"); v && v->AsU64()) {
    meta.disc_count = static_cast<u32>(*v->AsU64());
  }
  if (const auto* v = root.Find("dlc_count"); v && v->AsU64()) {
    meta.dlc_count = static_cast<u32>(*v->AsU64());
  }
  if (const auto* v = root.Find("mounts"); v && v->AsArray()) {
    for (const JsonValue& m : *v->AsArray()) {
      if (const std::string* s = m.AsString(); s && !s->empty()) {
        meta.mounts.push_back(*s);
      }
    }
  }

  const JsonValue* entries_val = root.Find("entries");
  const JsonArray* entries_arr = entries_val ? entries_val->AsArray() : nullptr;
  if (!entries_arr) {
    return corrupt("TOC missing 'entries' array");
  }

  std::vector<M360Entry> entries;
  entries.reserve(entries_arr->size());

  for (size_t i = 0; i < entries_arr->size(); ++i) {
    const JsonValue& item = (*entries_arr)[i];
    if (!item.AsObject()) {
      return corrupt(std::format("TOC entry {} is not an object", i));
    }
    const JsonValue* mount_v = item.Find("mount");
    const JsonValue* path_v = item.Find("path");
    const JsonValue* offset_v = item.Find("offset");
    const JsonValue* size_v = item.Find("size");
    const std::string* mount_s = mount_v ? mount_v->AsString() : nullptr;
    const std::string* path_s = path_v ? path_v->AsString() : nullptr;
    const auto offset_u = offset_v ? offset_v->AsU64() : std::nullopt;
    const auto size_u = size_v ? size_v->AsU64() : std::nullopt;
    if (!mount_s || mount_s->empty() || !path_s || !offset_u || !size_u) {
      return corrupt(std::format("TOC entry {} missing required mount/path/offset/size", i));
    }
    if (!ValidateNormalizedEntryPath(*path_s)) {
      return corrupt(std::format("TOC entry {} has invalid path '{}'", i, *path_s));
    }
    M360Compression compression = M360Compression::kNone;
    if (const auto* comp_v = item.Find("compression")) {
      const std::string* comp_s = comp_v->AsString();
      if (!comp_s) {
        return corrupt(std::format("TOC entry {} 'compression' must be a string", i));
      }
      if (*comp_s == "zlib") {
        compression = M360Compression::kZlib;
      } else if (*comp_s == "lz4") {
        compression = M360Compression::kLZ4;
      } else if (*comp_s == "lzfse") {
        compression = M360Compression::kLZFSE;
      } else if (*comp_s != "none") {
        return Err<std::shared_ptr<M360Archive>>(
            ForwardCompatError(std::format("M360 compression codec '{}'", *comp_s)));
      }
    }
    const bool compressed = compression != M360Compression::kNone;
    u64 stored_size = *size_u;
    u32 block_size = 0;
    const JsonValue* stored_v = item.Find("stored_size");
    if (stored_v && !stored_v->AsU64()) {
      return corrupt(std::format("TOC entry {} has invalid 'stored_size'", i));
    }
    if (compressed) {
      if (!stored_v) {
        return corrupt(std::format("TOC entry {} is compressed but has no 'stored_size'", i));
      }
      stored_size = *stored_v->AsU64();
      u64 bs = kM360DefaultBlockSize;
      if (const auto* bs_v = item.Find("block_size")) {
        const auto bs_u = bs_v->AsU64();
        if (!bs_u || *bs_u < kM360MinBlockSize || *bs_u > kM360MaxBlockSize ||
            !std::has_single_bit(*bs_u)) {
          return corrupt(std::format("TOC entry {} has invalid 'block_size'", i));
        }
        bs = *bs_u;
      }
      block_size = static_cast<u32>(bs);
      const u64 block_count = (*size_u + bs - 1) / bs;
      if (block_count > 0xFFFFFFFFull || stored_size < 4 + 4 * block_count) {
        return corrupt(std::format("TOC entry {} stored_size {} too small for {} blocks", i,
                                   stored_size, block_count));
      }
    } else if (stored_v && *stored_v->AsU64() != *size_u) {
      return corrupt(std::format("TOC entry {} uncompressed but stored_size != size", i));
    }
    if (*offset_u > toc_offset || stored_size > toc_offset - *offset_u) {
      return corrupt(std::format(
          "TOC entry {} ('{}:{}') slice [{}, +{}) exceeds toc_offset {}", i, *mount_s, *path_s,
          *offset_u, stored_size, toc_offset));
    }
    if (stored_size > 0 && *offset_u < kM360HeaderSize) {
      return corrupt(std::format("TOC entry {} ('{}:{}') overlaps 64-byte header", i, *mount_s,
                                 *path_s));
    }

    M360Entry entry;
    entry.mount = *mount_s;
    entry.path = *path_s;
    entry.offset = *offset_u;
    entry.size = *size_u;
    entry.stored_size = stored_size;
    entry.compression = compression;
    entry.block_size = block_size;
    if (const auto* crc_v = item.Find("crc32")) {
      entry.crc32 = ParseCrc32Field(*crc_v);
      if (!entry.crc32) {
        return corrupt(std::format("TOC entry {} has invalid 'crc32'", i));
      }
    }
    if (const auto* disc_v = item.Find("disc"); disc_v && disc_v->AsU64()) {
      entry.disc = static_cast<u32>(*disc_v->AsU64());
    }
    entries.push_back(std::move(entry));
  }

  auto toc = std::make_shared<ParsedToc>(ParsedToc{std::move(meta), std::move(entries)});
  auto fresh = std::make_shared<M360Archive>(Key{}, std::move(file), toc);
  auto [shared, inserted] =
      StoreOrReuseArchiveCache(id.canonical_path, id.stamp, std::move(fresh), std::move(toc), false);
  if (inserted) {
    REXFS_INFO("opened M360 '{}' (game_id='{}', title_id='{}', {} entries, {} bytes)", utf8_path,
               shared->GetMetadata().game_id, shared->GetMetadata().title_id,
               shared->GetEntries().size(), shared->GetTotalSize());
  }
  return shared;
}

M360BlockCacheStats M360Archive::GetBlockCacheStats() const {
  M360BlockCacheStats stats{};
  for (BlockCacheShard& shard : cache_shards_) {
    std::lock_guard lock(shard.mutex);
    stats.hits += shard.hits;
    stats.misses += shard.misses;
    stats.evictions += shard.evictions;
    stats.cached_blocks += shard.cached_slots;
    stats.cached_bytes += shard.cached_bytes;
  }
  return stats;
}

void M360Archive::ClearBlockCache() const {
  for (BlockCacheShard& shard : cache_shards_) {
    std::array<std::unique_ptr<u8[]>, kBlockCacheSlotsPerShard> to_free;
    {
      std::lock_guard lock(shard.mutex);
      shard.keys.fill(kInvalidBlockKey);
      shard.stamps.fill(0);
      for (size_t i = 0; i < kBlockCacheSlotsPerShard; ++i) {
        to_free[i] = std::move(shard.slots[i].data);
        shard.slots[i].size = 0;
        shard.slots[i].capacity = 0;
      }
      shard.clock = 0;
      shard.cached_bytes = 0;
      shard.cached_slots = 0;
      shard.hits = 0;
      shard.misses = 0;
      shard.evictions = 0;
    }
  }
}

bool M360Archive::HasMount(std::string_view mount) const {
  return std::ranges::any_of(toc_->entries, [&](const M360Entry& entry) {
    return string::utf8_equal_case(entry.mount, mount);
  });
}

std::vector<const M360Entry*> M360Archive::EntriesForMount(std::string_view mount) const {
  std::vector<const M360Entry*> out;
  for (const M360Entry& entry : toc_->entries) {
    if (string::utf8_equal_case(entry.mount, mount)) {
      out.push_back(&entry);
    }
  }
  return out;
}

Result<size_t> M360Archive::ReadAt(u64 file_offset, std::span<u8> buffer) const {
  size_t total_read = 0;
  while (total_read < buffer.size()) {
    REX_TRY(size_t n, file_->Read(file_offset + total_read, buffer.subspan(total_read)));
    if (n == 0) {
      break;
    }
    total_read += n;
  }
  return total_read;
}

Result<void> M360Archive::ReadExact(u64 file_offset, std::span<u8> buffer) const {
  REX_TRY(size_t got, ReadAt(file_offset, buffer));
  if (got != buffer.size()) {
    return Err(BuildError(FileSystemError::kIO,
                          std::format("short M360 read at {} (expected {}, got {})", file_offset,
                                      buffer.size(), got)));
  }
  return Ok();
}

Result<size_t> M360Archive::ReadSlice(const M360Entry& entry, u64 rel_offset,
                                      std::span<u8> buffer) const {
  if (buffer.empty() || rel_offset >= entry.size) {
    return size_t{0};
  }
  const u64 remaining = entry.size - rel_offset;
  const size_t to_read =
      static_cast<size_t>(std::min<u64>(static_cast<u64>(buffer.size()), remaining));
  if (entry.compression != M360Compression::kNone) {
    return ReadCompressed(entry, rel_offset, buffer.first(to_read));
  }
  return ReadAt(entry.offset + rel_offset, buffer.first(to_read));
}

Result<const M360Archive::BlockTable*> M360Archive::GetBlockTable(const M360Entry& entry,
                                                                  size_t index) const {
  if (const BlockTable* existing = block_table_ptrs_[index].load(std::memory_order_acquire)) {
    return existing;
  }
  const auto corrupt = [&](std::string detail) {
    return Err<const BlockTable*>(BuildError(
        FileSystemError::kCorrupt,
        std::format("M360 entry '{}:{}' block table: {}", entry.mount, entry.path, detail)));
  };
  const u64 count = (entry.size + entry.block_size - 1) / entry.block_size;
  // Open() guaranteed stored_size >= 4 + 4 * count, so the table fits in the entry's range.
  std::vector<u8> raw(static_cast<size_t>(4 + 4 * count));
  if (auto r = ReadExact(entry.offset, raw); !r) {
    return Err<const BlockTable*>(r.error());
  }
  if (LoadLE32(raw.data()) != count) {
    return corrupt(std::format("block_count {} != expected {}", LoadLE32(raw.data()), count));
  }
  auto table = std::make_unique<BlockTable>();
  table->words.resize(static_cast<size_t>(count));
  table->starts.resize(static_cast<size_t>(count));
  u64 pos = entry.offset + raw.size();
  const u64 end = entry.offset + entry.stored_size;
  for (size_t b = 0; b < count; ++b) {
    const u32 word = LoadLE32(raw.data() + 4 + 4 * b);
    const u64 logical = std::min<u64>(entry.block_size, entry.size - b * u64{entry.block_size});
    const u32 len = word & ~kM360RawBlockFlag;
    // Raw blocks hold exactly the logical bytes; compressed blocks must be strictly smaller.
    const bool ok = (word & kM360RawBlockFlag) ? len == logical : (len > 0 && len < logical);
    if (!ok || len > end - pos) {
      return corrupt(std::format("block {} has invalid stored length word {:#010x}", b, word));
    }
    table->words[b] = word;
    table->starts[b] = pos;
    pos += len;
  }
  if (pos != end) {
    return corrupt(std::format("blocks end at {} but stored_size ends at {}", pos, end));
  }
  std::lock_guard lock(block_table_mutex_);
  if (const BlockTable* existing = block_table_ptrs_[index].load(std::memory_order_relaxed)) {
    return existing;
  }
  const BlockTable* raw_ptr = table.get();
  block_tables_owned_.push_back(std::move(table));
  block_table_ptrs_[index].store(raw_ptr, std::memory_order_release);
  return raw_ptr;
}

Result<void> M360Archive::DecodeBlock(const M360Entry& entry, u64 start, u32 stored,
                                      std::span<u8> out) const {
  std::unique_ptr<u8[]> temp_compressed;
  std::span<u8> compressed_span;
  if (stored <= kThreadScratchRetainBytes) {
    ThreadScratch& tl = GetThreadScratch();
    if (tl.compressed_cap < stored) {
      const size_t alloc_size = std::max<size_t>(stored, kM360DefaultBlockSize);
      tl.compressed = std::make_unique_for_overwrite<u8[]>(alloc_size);
      tl.compressed_cap = alloc_size;
    }
    compressed_span = std::span<u8>(tl.compressed.get(), stored);
  } else {
    temp_compressed = std::make_unique_for_overwrite<u8[]>(stored);
    compressed_span = std::span<u8>(temp_compressed.get(), stored);
  }
  REX_TRY_VOID(ReadExact(start, compressed_span));
  size_t decoded = 0;
#if defined(__APPLE__)
  // COMPRESSION_ZLIB is raw RFC 1951 DEFLATE (no zlib header); LZ4_RAW is a bare LZ4 block.
  // libcompression's LZ4 measured ~3x faster than the portable decoder on Apple Silicon.
  const compression_algorithm algo = entry.compression == M360Compression::kLZ4
                                         ? COMPRESSION_LZ4_RAW
                                     : entry.compression == M360Compression::kLZFSE
                                         ? COMPRESSION_LZFSE
                                         : COMPRESSION_ZLIB;
  decoded = compression_decode_buffer(out.data(), out.size(), compressed_span.data(),
                                      compressed_span.size(), nullptr, algo);
#else
  if (entry.compression == M360Compression::kLZ4) {
    decoded = M360DecodeLZ4Block(compressed_span, out).value_or(0);
  } else if (entry.compression == M360Compression::kLZFSE) {
    return Err(ForwardCompatError("M360 compression codec 'lzfse'"));
  } else {
    return Err(BuildError(FileSystemError::kUnsupported,
                          std::format("M360 entry '{}:{}': zlib blocks need Apple libcompression",
                                      entry.mount, entry.path)));
  }
#endif
  if (decoded != out.size()) {
    REXFS_ERROR("M360 entry '{}:{}' has a corrupt compressed block at file offset {}", entry.mount,
                entry.path, start);
    return Err(BuildError(FileSystemError::kCorrupt,
                          std::format("M360 entry '{}:{}': corrupt compressed block at {}",
                                      entry.mount, entry.path, start)));
  }
  return Ok();
}

bool M360Archive::LookupCachedBlock(BlockCacheShard& shard, u64 key, size_t in_block,
                                    std::span<u8> out) {
  std::lock_guard lock(shard.mutex);
  for (size_t i = 0; i < kBlockCacheSlotsPerShard; ++i) {
    if (shard.keys[i] == key) {
      shard.stamps[i] = ++shard.clock;
      ++shard.hits;
      std::memcpy(out.data(), shard.slots[i].data.get() + in_block, out.size());
      return true;
    }
  }
  ++shard.misses;
  return false;
}

void M360Archive::InsertCachedBlock(BlockCacheShard& shard, u64 key, std::unique_ptr<u8[]> data,
                                    u32 logical, u32 capacity, std::unique_ptr<u8[]>& recycled_out,
                                    size_t& recycled_cap_out) {
  std::unique_ptr<u8[]> evicted_buf;
  size_t evicted_cap = 0;
  std::vector<std::unique_ptr<u8[]>> deferred_frees;
  {
    std::lock_guard lock(shard.mutex);
    bool already_present = false;
    for (size_t i = 0; i < kBlockCacheSlotsPerShard; ++i) {
      if (shard.keys[i] == key) {
        shard.stamps[i] = ++shard.clock;
        evicted_buf = std::move(data);
        evicted_cap = capacity;
        already_present = true;
        break;
      }
    }
    if (!already_present) {
      while (shard.cached_slots > 0 &&
             (shard.cached_slots >= kBlockCacheSlotsPerShard ||
              shard.cached_bytes + capacity > kBlockCacheShardBytes)) {
        size_t victim = kBlockCacheSlotsPerShard;
        u64 min_stamp = std::numeric_limits<u64>::max();
        for (size_t i = 0; i < kBlockCacheSlotsPerShard; ++i) {
          if (shard.keys[i] != kInvalidBlockKey && shard.stamps[i] < min_stamp) {
            min_stamp = shard.stamps[i];
            victim = i;
          }
        }
        if (victim == kBlockCacheSlotsPerShard) {
          break;
        }
        BlockSlot& slot = shard.slots[victim];
        shard.cached_bytes -= slot.capacity;
        --shard.cached_slots;
        ++shard.evictions;
        shard.keys[victim] = kInvalidBlockKey;
        shard.stamps[victim] = 0;
        const size_t cap = slot.capacity;
        slot.size = 0;
        slot.capacity = 0;
        if (!evicted_buf && cap <= kThreadScratchRetainBytes) {
          evicted_buf = std::move(slot.data);
          evicted_cap = cap;
        } else if (slot.data) {
          deferred_frees.push_back(std::move(slot.data));
        }
      }
      for (size_t i = 0; i < kBlockCacheSlotsPerShard; ++i) {
        if (shard.keys[i] == kInvalidBlockKey) {
          shard.keys[i] = key;
          shard.stamps[i] = ++shard.clock;
          shard.slots[i].data = std::move(data);
          shard.slots[i].size = logical;
          shard.slots[i].capacity = capacity;
          shard.cached_bytes += capacity;
          ++shard.cached_slots;
          break;
        }
      }
    }
  }
  recycled_out = std::move(evicted_buf);
  recycled_cap_out = evicted_cap;
}

Result<size_t> M360Archive::ReadCompressed(const M360Entry& entry, u64 rel_offset,
                                           std::span<u8> buffer) const {
  const M360Entry* base = toc_->entries.data();
  if (std::less<>{}(&entry, base) || !std::less<>{}(&entry, base + toc_->entries.size())) {
    return Err<size_t>(BuildError(FileSystemError::kCorrupt, "M360 entry not in this archive"));
  }
  const size_t index = static_cast<size_t>(&entry - base);
  REX_TRY(const BlockTable* table, GetBlockTable(entry, index));
  const u64 bs = entry.block_size;
  size_t done = 0;
  while (done < buffer.size()) {
    const u64 pos = rel_offset + done;
    const u64 b = pos / bs;
    const u64 in_block = pos % bs;
    const u64 logical = std::min<u64>(bs, entry.size - b * bs);
    const size_t n = static_cast<size_t>(std::min<u64>(logical - in_block, buffer.size() - done));
    const std::span<u8> out = buffer.subspan(done, n);
    const u32 word = table->words[b];
    const u64 start = table->starts[b];
    if (word & kM360RawBlockFlag) {
      REX_TRY_VOID(ReadExact(start + in_block, out));
    } else {
      const u64 key = (static_cast<u64>(index) << 32) | b;
      const size_t shard_idx = static_cast<size_t>(
          (b ^ (static_cast<u64>(index) * 0x9E3779B9u)) & (kBlockCacheShards - 1));
      BlockCacheShard& shard = cache_shards_[shard_idx];
      if (!LookupCachedBlock(shard, key, static_cast<size_t>(in_block), out)) {
        if (n == logical) {
          // Whole-block miss: decode straight into the caller's buffer to avoid cache pollution.
          REX_TRY_VOID(DecodeBlock(entry, start, word, out));
        } else if (logical > kBlockCacheShardBytes) {
          // Block larger than a shard's RAM budget: decode ephemerally without caching.
          auto temp = std::make_unique_for_overwrite<u8[]>(static_cast<size_t>(logical));
          REX_TRY_VOID(
              DecodeBlock(entry, start, word, std::span<u8>(temp.get(), static_cast<size_t>(logical))));
          std::memcpy(out.data(), temp.get() + in_block, n);
        } else {
          const size_t target_cap =
              entry.block_size <= kM360DefaultBlockSize
                  ? static_cast<size_t>(std::max<u64>(logical, entry.block_size))
                  : static_cast<size_t>(logical);
          ThreadScratch& tl = GetThreadScratch();
          std::unique_ptr<u8[]> buf;
          size_t buf_cap = 0;
          if (tl.decoded && tl.decoded_cap >= static_cast<size_t>(logical) &&
              tl.decoded_cap <= target_cap) {
            buf = std::move(tl.decoded);
            buf_cap = tl.decoded_cap;
            tl.decoded_cap = 0;
          } else {
            buf = std::make_unique_for_overwrite<u8[]>(target_cap);
            buf_cap = target_cap;
          }
          if (auto r = DecodeBlock(entry, start, word,
                                   std::span<u8>(buf.get(), static_cast<size_t>(logical)));
              !r) {
            if (buf_cap <= kThreadScratchRetainBytes && !tl.decoded) {
              tl.decoded = std::move(buf);
              tl.decoded_cap = buf_cap;
            }
            return Err<size_t>(r.error());
          }
          std::memcpy(out.data(), buf.get() + in_block, n);
          std::unique_ptr<u8[]> recycled;
          size_t recycled_cap = 0;
          InsertCachedBlock(shard, key, std::move(buf), static_cast<u32>(logical),
                            static_cast<u32>(buf_cap), recycled, recycled_cap);
          if (recycled && recycled_cap <= kThreadScratchRetainBytes && !tl.decoded) {
            tl.decoded = std::move(recycled);
            tl.decoded_cap = recycled_cap;
          }
        }
      }
    }
    done += n;
  }
  return done;
}

Result<std::vector<u8>> M360Archive::ReadEntry(const M360Entry& entry) const {
  if (entry.size > std::numeric_limits<size_t>::max()) {
    return Err<std::vector<u8>>(
        BuildError(FileSystemError::kCorrupt, "M360 entry size exceeds addressable memory"));
  }
  std::vector<u8> data(static_cast<size_t>(entry.size));
  if (data.empty()) {
    return data;
  }
  REX_TRY(size_t got, ReadSlice(entry, 0, data));
  if (got != data.size()) {
    return Err<std::vector<u8>>(BuildError(
        FileSystemError::kIO,
        std::format("short read from M360 entry '{}:{}' (expected {}, got {})", entry.mount,
                    entry.path, data.size(), got)));
  }
  return data;
}

Result<void> M360Archive::VerifyEntry(const M360Entry& entry) const {
  if (!entry.crc32) {
    return Ok();
  }
  REX_TRY(std::vector<u8> data, ReadEntry(entry));
  const u32 actual = ComputeCRC32(data);
  if (actual != *entry.crc32) {
    return Err(BuildError(
        FileSystemError::kCorrupt,
        std::format("M360 entry '{}:{}': CRC32 mismatch: expected {:#010x}, computed {:#010x}",
                    entry.mount, entry.path, *entry.crc32, actual)));
  }
  return Ok();
}

Result<void> M360Archive::VerifyAllEntries() const {
  for (const M360Entry& entry : toc_->entries) {
    REX_TRY_VOID(VerifyEntry(entry));
  }
  return Ok();
}

Result<std::vector<u8>> M360Archive::ReadLayeredMetaFile(const std::filesystem::path& base_path,
                                                         std::string_view rel_path) {
  if (rel_path.empty()) {
    return Err<std::vector<u8>>(
        BuildError(FileSystemError::kNotFound, "not an M360 archive or empty meta path"));
  }
  if (!HasCachedArchiveOrToc(base_path) && !IsM360File(base_path)) {
    return Err<std::vector<u8>>(
        BuildError(FileSystemError::kNotFound, "not an M360 archive or empty meta path"));
  }
  std::vector<std::shared_ptr<M360Archive>> archives;
  REX_TRY(std::shared_ptr<M360Archive> base, Open(base_path));
  archives.push_back(std::move(base));
  for (const std::filesystem::path& sidecar : FindSidecarLayers(base_path)) {
    auto layer = Open(sidecar);
    if (!layer) {
      REXFS_WARN("skipping invalid sidecar M360 '{}' while reading meta/{}: {}",
                 string::PathToUTF8(sidecar), rel_path, layer.error().message);
      continue;
    }
    archives.push_back(std::move(*layer));
  }
  // Search from last layer backwards so later sidecars override earlier layers.
  for (auto it = archives.rbegin(); it != archives.rend(); ++it) {
    const M360Archive& archive = **it;
    for (const M360Entry* entry : archive.EntriesForMount("meta")) {
      if (string::utf8_equal_case(entry->path, rel_path)) {
        return archive.ReadEntry(*entry);
      }
    }
  }
  return Err<std::vector<u8>>(
      BuildError(FileSystemError::kNotFound, std::format("meta/{} not found in M360", rel_path)));
}

}  // namespace rex::filesystem
