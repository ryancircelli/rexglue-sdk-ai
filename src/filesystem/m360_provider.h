// SPDX-License-Identifier: 0BSD
/**
 * @file        filesystem/m360_provider.h
 * @brief       Read-only VFS provider backed by one or more layered .m360 archives
 *
 * @license     0BSD / BSD 3-Clause License
 */

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <rex/filesystem/mount.h>
#include <rex/result.h>

#include "filesystem/m360_archive.h"
#include "filesystem/provider.h"

namespace rex::filesystem {

/**
 * Serves one logical mount slice ("game", "update", "content", ...) across one base .m360 archive
 * plus zero or more sidecar overlay .m360 archives (later layers override earlier entries for the
 * same case-insensitive path).
 */
class M360Provider final : public Provider {
  struct Key {};

 public:
  M360Provider(Key, MountEntry entry, std::vector<std::shared_ptr<M360Archive>> archives);

  /**
   * Opens the .m360 archive at `entry.source` and builds the node tree for `entry.mount_slice`
   * (defaulting to "game" when empty). kWritable is cleared.
   */
  [[nodiscard]] static Result<std::unique_ptr<Provider>> Create(const MountEntry& entry);

  /**
   * Builds a provider over one already-opened M360Archive.
   */
  [[nodiscard]] static Result<std::unique_ptr<Provider>> CreateFromArchive(
      const MountEntry& entry, std::shared_ptr<M360Archive> archive);

  /**
   * Builds a layered provider over an ordered list of M360Archives (base first, then sidecars).
   */
  [[nodiscard]] static Result<std::unique_ptr<Provider>> CreateFromArchives(
      const MountEntry& entry, std::vector<std::shared_ptr<M360Archive>> archives);

  [[nodiscard]] VolumeStat GetVolume() const override;

  [[nodiscard]] const std::vector<std::shared_ptr<M360Archive>>& GetArchives() const {
    return archives_;
  }

 private:
  [[nodiscard]] Result<void> BuildTree(std::string_view mount_slice);

  std::vector<std::shared_ptr<M360Archive>> archives_;
};

/** A file or directory node inside an M360Provider. */
class M360ProviderNode final : public Node {
 public:
  /** Directory node constructor. */
  M360ProviderNode(M360Provider& provider, Node* parent, std::string path);

  /** File node constructor. */
  M360ProviderNode(M360Provider& provider, Node* parent, std::string path,
                   std::shared_ptr<M360Archive> archive, const M360Entry& entry);

  /** Replaces this file node's backing entry with a higher-priority overlay layer entry. */
  void OverrideEntry(std::shared_ptr<M360Archive> archive, const M360Entry& entry);

  [[nodiscard]] Result<std::unique_ptr<NodeStream>> Open(Access access) override;

 private:
  std::shared_ptr<M360Archive> archive_;
  const M360Entry* entry_ = nullptr;
};

}  // namespace rex::filesystem
