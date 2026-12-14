// SPDX-License-Identifier: 0BSD
/**
 * @file        filesystem/m360_archive.h
 * @brief       Read-only pread()-backed reader for .m360 single-file containers
 *
 * @license     0BSD / BSD 3-Clause License
 */

#pragma once

#include <filesystem>
#include <memory>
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
inline constexpr u16 kM360Version = 1;
inline constexpr u64 kM360MaxTocSize = 64ull * 1024ull * 1024ull;

struct M360Entry {
  std::string mount;
  std::string path; /**< Normalized forward-slash relative path without leading '/'. */
  u64 offset = 0;
  u64 size = 0;
  u32 disc = 0; /**< Optional 1-based disc number, 0 if unspecified. */
};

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
 * Clean-room reader for uncompressed, 4096-byte-aligned .m360 archives.
 *
 * Uses a single shared read-only HostFile handle with positional pread() I/O:
 * stateless and thread-safe across concurrent guest threads, with zero mmap VA pressure.
 */
class M360Archive final : public NonCopyable {
  struct Key {};

 public:
  M360Archive(Key, std::unique_ptr<HostFile> file, M360Metadata metadata,
              std::vector<M360Entry> entries);

  /**
   * Checks whether `path` is a regular file beginning with the v1 M360 header magic.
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
   * Reads up to `buffer.size()` bytes from `entry` starting at `rel_offset` via positional I/O.
   * Thread-safe and lock-free.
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
  [[nodiscard]] Result<size_t> ReadAt(u64 file_offset, std::span<u8> buffer) const;

  std::unique_ptr<HostFile> file_;
  M360Metadata metadata_;
  std::vector<M360Entry> entries_;
};

}  // namespace rex::filesystem
