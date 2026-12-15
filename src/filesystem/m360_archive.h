// SPDX-License-Identifier: 0BSD
/**
 * @file        filesystem/m360_archive.h
 * @brief       Read-only pread()-backed reader for .m360 single-file containers
 *
 * @license     0BSD / BSD 3-Clause License
 */

#pragma once

#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "filesystem/host_file.h"

namespace rex::filesystem {

inline constexpr size_t kM360HeaderSize = 64;
inline constexpr u16 kM360Version = 1;
/** v2 adds optional per-entry block compression; uncompressed v2 entries read exactly like v1. */
inline constexpr u16 kM360VersionCompressed = 2;
inline constexpr u64 kM360MaxTocSize = 64ull * 1024ull * 1024ull;
inline constexpr u32 kM360DefaultBlockSize = 64u * 1024u;
inline constexpr u32 kM360MinBlockSize = 4u * 1024u;
inline constexpr u32 kM360MaxBlockSize = 16u * 1024u * 1024u;
/** Set in a block-table word when that block is stored raw (low 31 bits = raw length). */
inline constexpr u32 kM360RawBlockFlag = 0x80000000u;
/** Decoded-block LRU budget per archive. */
inline constexpr size_t kM360BlockCacheBytes = 8u * 1024u * 1024u;

enum class M360Compression : u8 { kNone, kZlib, kLZ4 };

struct M360Entry {
  std::string mount;
  std::string path; /**< Normalized forward-slash relative path without leading '/'. */
  u64 offset = 0;
  u64 size = 0;        /**< Logical (decoded) size. */
  u64 stored_size = 0; /**< Bytes on disk at `offset`; equals `size` when uncompressed. */
  u32 disc = 0;        /**< Optional 1-based disc number, 0 if unspecified. */
  M360Compression compression = M360Compression::kNone;
  u32 block_size = 0; /**< Logical bytes per block; 0 when uncompressed. */
};

/**
 * Portable decoder for one raw LZ4 block (no frame), used where Apple libcompression is absent.
 * Decodes into `dst`. Returns the decoded size, or nullopt when the
 * input is malformed or would overflow `dst`. Never reads or writes out of bounds.
 */
[[nodiscard]] std::optional<size_t> M360DecodeLZ4Block(std::span<const u8> src, std::span<u8> dst);

struct M360Metadata {
  u32 version = 0;
  std::string game_id;
  std::string title_id;
  std::string display_name;
  std::string update_label;
  u32 disc_count = 1;
  u32 dlc_count = 0;
  u32 payload_align = 4096;
  u64 total_size = 0;
  u64 toc_offset = 0;
  u64 toc_size = 0;
  u32 toc_crc32 = 0;
  std::vector<std::string> mounts;
};

/**
 * Clean-room reader for 4096-byte-aligned .m360 archives (v1 uncompressed, v2 optional
 * per-entry seekable block compression).
 *
 * Uses a single shared read-only HostFile handle with positional pread() I/O, thread-safe across
 * concurrent guest threads with zero mmap VA pressure. Uncompressed entries are lock-free;
 * compressed entries share a small mutex-guarded decoded-block LRU.
 */
class M360Archive final : public NonCopyable {
  struct Key {};

 public:
  M360Archive(Key, std::unique_ptr<HostFile> file, M360Metadata metadata,
              std::vector<M360Entry> entries);

  /**
   * Checks whether `path` is a regular file beginning with the v1 or v2 M360 header magic.
   */
  [[nodiscard]] static bool IsM360File(const std::filesystem::path& path);

  /**
   * Discovers sibling sidecar overlay archives in the same directory matching `<stem>-*.m360`
   * or `<stem>.*.m360`, sorted lexicographically (case-insensitive).
   */
  [[nodiscard]] static std::vector<std::filesystem::path> FindSidecarLayers(
      const std::filesystem::path& base_path);

  /**
   * Opens and validates an .m360 archive, verifying magic, total_size (truncation check),
   * TOC CRC32, JSON schema, and every entry's byte bounds.
   */
  [[nodiscard]] static Result<std::shared_ptr<M360Archive>> Open(const std::filesystem::path& path);

  /** Computes standard IEEE 802.3 CRC32 (polynomial 0xEDB88320). */
  [[nodiscard]] static u32 ComputeCRC32(std::span<const u8> data);

  [[nodiscard]] const M360Metadata& GetMetadata() const { return metadata_; }
  [[nodiscard]] const std::vector<M360Entry>& GetEntries() const { return entries_; }
  [[nodiscard]] u64 GetTotalSize() const { return metadata_.total_size; }

  /** Returns true when at least one entry belongs to `mount` (case-insensitive). */
  [[nodiscard]] bool HasMount(std::string_view mount) const;

  /** Returns pointers to all entries belonging to `mount` (case-insensitive). */
  [[nodiscard]] std::vector<const M360Entry*> EntriesForMount(std::string_view mount) const;

  /**
   * Reads up to `buffer.size()` logical bytes from `entry` starting at `rel_offset`.
   * Thread-safe; lock-free for uncompressed entries. Corrupt compressed blocks return kCorrupt.
   */
  [[nodiscard]] Result<size_t> ReadSlice(const M360Entry& entry, u64 rel_offset,
                                         std::span<u8> buffer) const;

  /**
   * Reads the entire payload of `entry` into a byte vector.
   */
  [[nodiscard]] Result<std::vector<u8>> ReadEntry(const M360Entry& entry) const;

  /**
   * Reads a file from the `meta` mount across `base_path` and any lexicographically layered
   * sibling sidecars (`<stem>-*.m360` / `<stem>.*.m360`), with later sidecars overriding earlier
   * ones (case-insensitive path match). Returns kNotFound if `base_path` is not an `.m360`
   * archive or the requested entry is absent.
   */
  [[nodiscard]] static Result<std::vector<u8>> ReadLayeredMetaFile(
      const std::filesystem::path& base_path, std::string_view rel_path);

 private:
  struct BlockTable {
    std::vector<u32> words;  /**< Per-block stored length, kM360RawBlockFlag if raw. */
    std::vector<u64> starts; /**< Absolute file offset of each block. */
  };
  using Block = std::shared_ptr<const std::vector<u8>>;

  [[nodiscard]] Result<size_t> ReadAt(u64 file_offset, std::span<u8> buffer) const;
  [[nodiscard]] Result<void> ReadExact(u64 file_offset, std::span<u8> buffer) const;
  [[nodiscard]] Result<size_t> ReadCompressed(const M360Entry& entry, u64 rel_offset,
                                              std::span<u8> buffer) const;
  [[nodiscard]] Result<std::shared_ptr<const BlockTable>> GetBlockTable(const M360Entry& entry,
                                                                        size_t index) const;
  [[nodiscard]] Result<void> DecodeBlock(const M360Entry& entry, u64 start, u32 stored,
                                         std::span<u8> out) const;

  std::unique_ptr<HostFile> file_;
  M360Metadata metadata_;
  std::vector<M360Entry> entries_;

  mutable std::mutex cache_mutex_;
  mutable std::unordered_map<size_t, std::shared_ptr<const BlockTable>> block_tables_;
  mutable std::list<std::pair<u64, Block>> lru_; /**< Front = most recently used. */
  mutable std::unordered_map<u64, std::list<std::pair<u64, Block>>::iterator> lru_index_;
  mutable size_t lru_bytes_ = 0;
};

}  // namespace rex::filesystem
