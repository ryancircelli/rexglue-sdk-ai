// SPDX-License-Identifier: 0BSD
/**
 * @file        filesystem/m360_archive.h
 * @brief       Read-only pread()-backed reader for .m360 single-file containers
 *
 * @license     0BSD / BSD 3-Clause License
 */

#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "filesystem/host_file.h"

namespace rex::filesystem {

inline constexpr size_t kM360HeaderSize = 64;
/** The only supported archive version. Newer versions fail with a "needs a newer Metal360" error. */
inline constexpr u16 kM360Version = 2;
inline constexpr u64 kM360MaxTocSize = 64ull * 1024ull * 1024ull;
inline constexpr u32 kM360DefaultBlockSize = 64u * 1024u;
inline constexpr u32 kM360MinBlockSize = 4u * 1024u;
inline constexpr u32 kM360MaxBlockSize = 16u * 1024u * 1024u;
/** Set in a block-table word when that block is stored raw (low 31 bits = raw length). */
inline constexpr u32 kM360RawBlockFlag = 0x80000000u;
/** Maximum number of decoded blocks held in an archive's LRU cache (64 slots). */
inline constexpr size_t kM360BlockCacheMaxSlots = 64u;
/** Maximum decoded-block LRU memory budget per archive (64 x 64 KiB = 4 MiB). */
inline constexpr size_t kM360BlockCacheBytes = 4u * 1024u * 1024u;

struct M360BlockCacheStats {
  u64 hits = 0;
  u64 misses = 0;
  u64 evictions = 0;
  size_t cached_blocks = 0;
  size_t cached_bytes = 0;
};

struct M360OpenCacheStats {
  u64 live_hits = 0;   /**< Open() reused a live shared M360Archive (TOC + FD + block cache). */
  u64 toc_hits = 0;    /**< Open() reused a cached parsed TOC without re-reading/re-parsing. */
  u64 cold_parses = 0; /**< Open() performed a full header + TOC read, CRC32, and JSON parse. */
};

/** kLZFSE decodes through Apple libcompression only; elsewhere it reports kUnsupported. */
enum class M360Compression : u8 { kNone, kZlib, kLZ4, kLZFSE };

struct M360Entry {
  std::string mount;
  std::string path; /**< Normalized forward-slash relative path without leading '/'. */
  u64 offset = 0;
  u64 size = 0;        /**< Logical (decoded) size. */
  u64 stored_size = 0; /**< Bytes on disk at `offset`; equals `size` when uncompressed. */
  u32 disc = 0;        /**< Optional 1-based disc number, 0 if unspecified. */
  M360Compression compression = M360Compression::kNone;
  u32 block_size = 0; /**< Logical bytes per block; 0 when uncompressed. */
  /** Optional IEEE CRC32 of the logical (decoded) bytes; absent in archives that omit it. */
  std::optional<u32> crc32;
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
 * Clean-room reader for 4096-byte-aligned .m360 v2 archives (optional per-entry seekable block
 * compression: lz4, lzfse, zlib, or none; optional per-entry CRC32).
 *
 * Uses a single shared read-only HostFile handle with positional pread() I/O, thread-safe across
 * concurrent guest threads with zero mmap VA pressure. Uncompressed entries are lock-free;
 * compressed entries use lock-free cached block tables and a bounded sharded decoded-block LRU.
 * Open() shares live parsed archive instances across the process via a weak cache keyed by
 * canonical path and file identity (mtime, size).
 */
class M360Archive final : public NonCopyable {
  struct Key {};

 public:
  struct ParsedToc {
    M360Metadata metadata;
    std::vector<M360Entry> entries;
  };

  M360Archive(Key, std::unique_ptr<HostFile> file, std::shared_ptr<const ParsedToc> toc);

  /**
   * Checks whether `path` is a regular file beginning with the M360 header magic and a version of 2 or newer
   * (newer versions are recognized so Open() can report a clear upgrade error).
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
   * TOC CRC32, JSON schema, and every entry's byte bounds. Reuses an already-open archive from
   * the process-wide weak cache when canonical path and file identity (mtime, size) match.
   */
  [[nodiscard]] static Result<std::shared_ptr<M360Archive>> Open(const std::filesystem::path& path);

  /** Returns a snapshot of decoded-block LRU cache counters and current occupancy. */
  [[nodiscard]] M360BlockCacheStats GetBlockCacheStats() const;

  /** Drops all cached decoded blocks and resets cache hit/miss/eviction counters. */
  void ClearBlockCache() const;

  /** Returns process-wide M360Archive::Open() cache statistics. */
  [[nodiscard]] static M360OpenCacheStats GetOpenCacheStats();

  /** Computes standard IEEE 802.3 CRC32 (polynomial 0xEDB88320). */
  [[nodiscard]] static u32 ComputeCRC32(std::span<const u8> data);

  [[nodiscard]] const M360Metadata& GetMetadata() const { return toc_->metadata; }
  [[nodiscard]] const std::vector<M360Entry>& GetEntries() const { return toc_->entries; }
  [[nodiscard]] u64 GetTotalSize() const { return toc_->metadata.total_size; }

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
   * Reads and decodes `entry` and compares its CRC32 with the TOC value. Entries without a
   * `crc32` are skipped (returns Ok). A mismatch returns kCorrupt.
   */
  [[nodiscard]] Result<void> VerifyEntry(const M360Entry& entry) const;

  /** Runs VerifyEntry() on every entry; stops at and returns the first failure. */
  [[nodiscard]] Result<void> VerifyAllEntries() const;

  /**
   * Reads a file from the `meta` mount across `base_path` and any lexicographically layered
   * sibling sidecars (`<stem>-*.m360` / `<stem>.*.m360`), with later sidecars overriding earlier
   * ones (case-insensitive path match). Returns kNotFound if `base_path` is not an `.m360`
   * archive or the requested entry is absent.
   */
  [[nodiscard]] static Result<std::vector<u8>> ReadLayeredMetaFile(
      const std::filesystem::path& base_path, std::string_view rel_path);

 private:
  static constexpr size_t kBlockCacheShards = 4;
  static constexpr size_t kBlockCacheSlotsPerShard = kM360BlockCacheMaxSlots / kBlockCacheShards;
  static constexpr size_t kBlockCacheShardBytes = kM360BlockCacheBytes / kBlockCacheShards;
  static constexpr u64 kInvalidBlockKey = std::numeric_limits<u64>::max();

  struct BlockTable {
    std::vector<u32> words;  /**< Per-block stored length, kM360RawBlockFlag if raw. */
    std::vector<u64> starts; /**< Absolute file offset of each block. */
  };

  struct BlockSlot {
    u32 size = 0;     /**< Valid logical bytes stored in `data`. */
    u32 capacity = 0; /**< Allocated capacity of `data`. */
    std::unique_ptr<u8[]> data;
  };

  struct alignas(64) BlockCacheShard {
    std::mutex mutex;
    std::array<u64, kBlockCacheSlotsPerShard> keys;
    std::array<u64, kBlockCacheSlotsPerShard> stamps;
    std::array<BlockSlot, kBlockCacheSlotsPerShard> slots;
    u64 clock = 0;
    size_t cached_bytes = 0;
    size_t cached_slots = 0;
    u64 hits = 0;
    u64 misses = 0;
    u64 evictions = 0;

    BlockCacheShard() {
      keys.fill(kInvalidBlockKey);
      stamps.fill(0);
    }
  };

  [[nodiscard]] Result<size_t> ReadAt(u64 file_offset, std::span<u8> buffer) const;
  [[nodiscard]] Result<void> ReadExact(u64 file_offset, std::span<u8> buffer) const;
  [[nodiscard]] Result<size_t> ReadCompressed(const M360Entry& entry, u64 rel_offset,
                                              std::span<u8> buffer) const;
  [[nodiscard]] Result<const BlockTable*> GetBlockTable(const M360Entry& entry,
                                                        size_t index) const;
  [[nodiscard]] Result<void> DecodeBlock(const M360Entry& entry, u64 start, u32 stored,
                                         std::span<u8> out) const;
  static bool LookupCachedBlock(BlockCacheShard& shard, u64 key, size_t in_block,
                                std::span<u8> out);
  static void InsertCachedBlock(BlockCacheShard& shard, u64 key, std::unique_ptr<u8[]> data,
                                u32 logical, u32 capacity, std::unique_ptr<u8[]>& recycled_out,
                                size_t& recycled_cap_out);

  std::unique_ptr<HostFile> file_;
  std::shared_ptr<const ParsedToc> toc_;

  mutable std::unique_ptr<std::atomic<const BlockTable*>[]> block_table_ptrs_;
  mutable std::mutex block_table_mutex_;
  mutable std::vector<std::unique_ptr<BlockTable>> block_tables_owned_;
  mutable std::array<BlockCacheShard, kBlockCacheShards> cache_shards_;
};

}  // namespace rex::filesystem
