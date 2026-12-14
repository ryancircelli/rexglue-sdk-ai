// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/filesystem/m360_synth.h
 * @brief       Writes synthetic .m360 archives for tests (m360_test,
 * metal_headless_precompile_test)
 *
 * @license     0BSD / BSD 3-Clause License
 */

#pragma once

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "rex_test.h"

#include <rex/math.h>
#include <rex/types.h>

#include "filesystem/m360_archive.h"

namespace rex::filesystem::test {

struct SynthEntry {
  std::string mount;
  std::string path;
  std::string data;
};

inline void StoreLE16(u8* dst, u16 v) {
  dst[0] = static_cast<u8>(v & 0xFFu);
  dst[1] = static_cast<u8>((v >> 8) & 0xFFu);
}

inline void StoreLE32(u8* dst, u32 v) {
  dst[0] = static_cast<u8>(v & 0xFFu);
  dst[1] = static_cast<u8>((v >> 8) & 0xFFu);
  dst[2] = static_cast<u8>((v >> 16) & 0xFFu);
  dst[3] = static_cast<u8>((v >> 24) & 0xFFu);
}

inline void StoreLE64(u8* dst, u64 v) {
  StoreLE32(dst, static_cast<u32>(v & 0xFFFFFFFFu));
  StoreLE32(dst + 4, static_cast<u32>(v >> 32));
}

inline std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out;
}

inline std::filesystem::path WriteSyntheticM360(const std::filesystem::path& out_path,
                                                const std::vector<SynthEntry>& entries,
                                                u32 align = 4096,
                                                std::string_view override_toc = {},
                                                bool corrupt_crc = false, size_t truncate_bytes = 0,
                                                std::string_view title_id = "415608C3") {
  std::vector<u8> buf(align, 0);
  std::vector<std::string> mounts;
  std::string entries_json = "[";
  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& e = entries[i];
    if (std::ranges::find(mounts, e.mount) == mounts.end()) {
      mounts.push_back(e.mount);
    }
    u64 offset = 0;
    const u64 size = e.data.size();
    if (size > 0) {
      const size_t aligned = static_cast<size_t>(RoundUpNonZero(u64{buf.size()}, u64{align}));
      buf.resize(aligned, 0);
      offset = buf.size();
      buf.insert(buf.end(), e.data.begin(), e.data.end());
    }
    if (i > 0) {
      entries_json += ",";
    }
    entries_json += std::format(R"({{"mount":"{}","path":"{}","offset":{},"size":{}}})",
                                EscapeJson(e.mount), EscapeJson(e.path), offset, size);
  }
  entries_json += "]";

  const size_t toc_offset = static_cast<size_t>(RoundUpNonZero(u64{buf.size()}, u64{align}));
  buf.resize(toc_offset, 0);

  std::string mounts_json = "[";
  for (size_t i = 0; i < mounts.size(); ++i) {
    if (i > 0)
      mounts_json += ",";
    mounts_json += std::format(R"("{}")", EscapeJson(mounts[i]));
  }
  mounts_json += "]";

  std::string toc =
      override_toc.empty()
          ? std::format(
                R"({{"version":1,"game_id":"test","title_id":"{}","display_name":"Test Title","disc_count":1,"mounts":{},"dlc_count":1,"entries":{}}})",
                title_id, mounts_json, entries_json)
          : std::string(override_toc);

  const u32 crc = M360Archive::ComputeCRC32(
      std::span<const u8>(reinterpret_cast<const u8*>(toc.data()), toc.size()));
  buf.insert(buf.end(), toc.begin(), toc.end());

  const u64 total_size = buf.size();
  buf[0] = 'M';
  buf[1] = '3';
  buf[2] = '6';
  buf[3] = '0';
  StoreLE16(buf.data() + 4, 1);
  StoreLE16(buf.data() + 6, 0);
  StoreLE64(buf.data() + 8, toc_offset);
  StoreLE64(buf.data() + 16, toc.size());
  StoreLE32(buf.data() + 24, corrupt_crc ? (crc ^ 0x12345678u) : crc);
  StoreLE32(buf.data() + 28, align);
  StoreLE64(buf.data() + 32, total_size);

  if (truncate_bytes > 0 && truncate_bytes < buf.size()) {
    buf.resize(buf.size() - truncate_bytes);
  }

  std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.is_open());
  out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
  REQUIRE(out.good());
  return out_path;
}

}  // namespace rex::filesystem::test
