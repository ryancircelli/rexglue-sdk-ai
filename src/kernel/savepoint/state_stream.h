// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/state_stream.h
 * @brief       Little-endian byte writer and bounds-checked reader for save point state
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/string/text.h>

namespace rex::kernel::savepoint {

/** Appends values to a byte buffer, host order (save points load only on the build that wrote them). */
struct Writer {
  std::vector<u8> bytes;

  void Put(const void* data, size_t size) {
    auto* p = static_cast<const u8*>(data);
    bytes.insert(bytes.end(), p, p + size);
  }
  template <typename T>
  void Put(T value) {
    Put(&value, sizeof(T));
  }
  void Str(std::string_view value) {
    Put(static_cast<u32>(value.size()));
    Put(value.data(), value.size());
  }
  /** Writes a u32 length, then whatever fill appends. */
  template <typename F>
  void Block(F&& fill) {
    const size_t at = bytes.size();
    Put(u32{0});
    fill();
    const u32 size = static_cast<u32>(bytes.size() - at - 4);
    std::memcpy(bytes.data() + at, &size, 4);
  }
};

/** Reads what a Writer wrote. Running past the end clears ok and reads zeros from then on. */
struct Reader {
  std::span<const u8> data;
  size_t at = 0;
  bool ok = true;

  const u8* Take(size_t size) {
    if (!ok || data.size() - at < size) {
      ok = false;
      return nullptr;
    }
    const u8* p = data.data() + at;
    at += size;
    return p;
  }
  template <typename T>
  T Get() {
    T value{};
    if (const u8* p = Take(sizeof(T))) {
      std::memcpy(&value, p, sizeof(T));
    }
    return value;
  }
  std::string Str() {
    const u32 size = Get<u32>();
    const u8* p = Take(size);
    return p ? std::string(reinterpret_cast<const char*>(p), size) : std::string();
  }
  /** Reads a Writer::Block as its own reader; this one moves past it. */
  Reader Block() {
    const u32 size = Get<u32>();
    const u8* p = Take(size);
    return p ? Reader{{p, size}} : Reader{{}, 0, false};
  }
  [[nodiscard]] bool AtEnd() const { return at == data.size(); }
};

/** Stores paths below a movable root relative to it, leaving outside paths absolute. */
inline void PutRootedPath(Writer& out, const std::filesystem::path& root,
                          const std::filesystem::path& path) {
  // A guest path (\Device\Content\7\x, game:\x) is not a host path: keep it as written.
  if (!path.is_absolute()) {
    out.Put<u8>(0);
    out.Str(rex::string::PathToUTF8(path));
    return;
  }
  const auto absolute_root = root.empty() ? std::filesystem::path()
                                          : std::filesystem::absolute(root).lexically_normal();
  const auto absolute_path = path.empty() ? path : std::filesystem::absolute(path).lexically_normal();
  const auto relative = absolute_root.empty() ? std::filesystem::path()
                                              : absolute_path.lexically_relative(absolute_root);
  const bool rooted = !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
  out.Put<u8>(rooted ? 1 : 0);
  out.Str(rex::string::PathToUTF8(rooted ? relative : absolute_path));
}

/** Restores a path written by PutRootedPath under the loading run's root. */
inline std::filesystem::path GetRootedPath(Reader& in, const std::filesystem::path& root) {
  const bool rooted = in.Get<u8>() != 0;
  std::filesystem::path path = rex::string::to_path(in.Str());
  if (!in.ok) return {};
  if (!rooted) return path;

  if (path.empty() || path.is_absolute() || root.empty()) {
    in.ok = false;
    return {};
  }
  for (const auto& component : path) {
    if (component == "..") {
      in.ok = false;
      return {};
    }
  }
  return std::filesystem::absolute(root).lexically_normal() / path;
}

}  // namespace rex::kernel::savepoint
