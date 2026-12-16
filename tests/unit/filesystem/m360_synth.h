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
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "rex_test.h"

#include <rex/math.h>
#include <rex/types.h>

#include "filesystem/m360_archive.h"

#if defined(__APPLE__)
#include <compression.h>
#endif

namespace rex::filesystem::test {

struct SynthEntry {
  std::string mount;
  std::string path;
  std::string data;
  /** "" = no TOC field, else "none" / "zlib" / "lz4" / "lzfse" (or any string, written verbatim). */
  std::string compression = {};
  u32 block_size = kM360DefaultBlockSize;
  /** When non-empty, written verbatim as the entry's on-disk bytes (block table + blocks). */
  std::string stored_override = {};
  /** When set, written as the entry's "crc32" TOC field (the value is not computed from `data`). */
  std::optional<u32> crc32 = {};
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

/** Builds `[u32 count][u32 words[count]][blocks...]`, given each block's stored bytes and raw flag. */
inline std::string BuildBlockStream(const std::vector<std::pair<std::string, bool>>& blocks) {
  std::string out(4 + 4 * blocks.size(), '\0');
  StoreLE32(reinterpret_cast<u8*>(out.data()), static_cast<u32>(blocks.size()));
  for (size_t b = 0; b < blocks.size(); ++b) {
    const u32 word = static_cast<u32>(blocks[b].first.size()) |
                     (blocks[b].second ? kM360RawBlockFlag : 0u);
    StoreLE32(reinterpret_cast<u8*>(out.data()) + 4 + 4 * b, word);
  }
  for (const auto& [bytes, raw] : blocks) {
    out += bytes;
  }
  return out;
}

/**
 * Encodes `data` as a v2 block stream the same way a packer must: each block is compressed and
 * stored raw (high bit set) unless the encoded form is strictly smaller.
 */
inline std::string EncodeBlocks(std::string_view data, std::string_view codec, u32 block_size) {
  std::vector<std::pair<std::string, bool>> blocks;
  for (size_t pos = 0; pos < data.size(); pos += block_size) {
    const std::string_view raw = data.substr(pos, block_size);
    std::string enc(raw.size() + 1024, '\0');
    size_t n = 0;
#if defined(__APPLE__)
    n = compression_encode_buffer(reinterpret_cast<u8*>(enc.data()), enc.size(),
                                  reinterpret_cast<const u8*>(raw.data()), raw.size(), nullptr,
                                  codec == "lz4"     ? COMPRESSION_LZ4_RAW
                                  : codec == "lzfse" ? COMPRESSION_LZFSE
                                                     : COMPRESSION_ZLIB);
#else
    (void)codec;  // No encoder off Apple: every block falls back to raw storage.
#endif
    if (n > 0 && n < raw.size()) {
      enc.resize(n);
      blocks.emplace_back(std::move(enc), false);
    } else {
      blocks.emplace_back(std::string(raw), true);
    }
  }
  return BuildBlockStream(blocks);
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
    const bool compressed = !e.compression.empty() && e.compression != "none";
    const std::string stored = !e.stored_override.empty() ? e.stored_override
                               : compressed ? EncodeBlocks(e.data, e.compression, e.block_size)
                                            : e.data;
    if (!stored.empty()) {
      const size_t aligned = static_cast<size_t>(RoundUpNonZero(u64{buf.size()}, u64{align}));
      buf.resize(aligned, 0);
      offset = buf.size();
      buf.insert(buf.end(), stored.begin(), stored.end());
    }
    if (i > 0) {
      entries_json += ",";
    }
    std::string extra;
    if (compressed) {
      extra = std::format(R"(,"compression":"{}","block_size":{},"stored_size":{})",
                          e.compression, e.block_size, stored.size());
    } else if (!e.compression.empty()) {
      extra = std::format(R"(,"compression":"{}")", e.compression);
    }
    if (e.crc32) {
      extra += std::format(R"(,"crc32":{})", *e.crc32);
    }
    entries_json += std::format(R"({{"mount":"{}","path":"{}","offset":{},"size":{}{}}})",
                                EscapeJson(e.mount), EscapeJson(e.path), offset, size, extra);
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
                R"({{"version":{},"game_id":"test","title_id":"{}","display_name":"Test Title","disc_count":1,"mounts":{},"dlc_count":1,"entries":{}}})",
                kM360Version, title_id, mounts_json, entries_json)
          : std::string(override_toc);

  const u32 crc = M360Archive::ComputeCRC32(
      std::span<const u8>(reinterpret_cast<const u8*>(toc.data()), toc.size()));
  buf.insert(buf.end(), toc.begin(), toc.end());

  const u64 total_size = buf.size();
  buf[0] = 'M';
  buf[1] = '3';
  buf[2] = '6';
  buf[3] = '0';
  StoreLE16(buf.data() + 4, kM360Version);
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
