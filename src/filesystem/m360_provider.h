// SPDX-License-Identifier: 0BSD
/**
 * @file        filesystem/m360_provider.h
 * @brief       Read-only VFS provider backed by an .m360 archive mount slice
 *
 * @license     0BSD / BSD 3-Clause License
 */

#pragma once

#include <memory>
#include <string>

#include <rex/filesystem/mount.h>
#include <rex/result.h>

#include "filesystem/m360_archive.h"
#include "filesystem/provider.h"

namespace rex::filesystem {

/** Serves one logical mount slice ("game", "update", "content", ...) of an .m360 archive read-only. */
class M360Provider final : public Provider {
  struct Key {};

 public:
  M360Provider(Key, MountEntry entry, std::shared_ptr<M360Archive> archive);

  /**
   * Opens the .m360 archive at `entry.source` and builds the node tree for `entry.mount_slice`
   * (defaulting to "game" when empty). kWritable is cleared.
   */
  [[nodiscard]] static Result<std::unique_ptr<Provider>> Create(const MountEntry& entry);

  /**
   * Builds a provider over an already-opened M360Archive (sharing one file descriptor and TOC
   * across game:/update:/content: mounts).
   */
  [[nodiscard]] static Result<std::unique_ptr<Provider>> CreateFromArchive(
      const MountEntry& entry, std::shared_ptr<M360Archive> archive);

  [[nodiscard]] VolumeStat GetVolume() const override;

  [[nodiscard]] const M360Archive& GetArchive() const { return *archive_; }
  [[nodiscard]] const std::shared_ptr<M360Archive>& GetSharedArchive() const { return archive_; }

 private:
  [[nodiscard]] Result<void> BuildTree(std::string_view mount_slice);

  std::shared_ptr<M360Archive> archive_;
};

/** A file or directory node inside an M360Provider. */
class M360ProviderNode final : public Node {
 public:
  /** Directory node constructor. */
  M360ProviderNode(M360Provider& provider, Node* parent, std::string path);

  /** File node constructor. */
  M360ProviderNode(M360Provider& provider, Node* parent, std::string path, const M360Entry& entry);

  [[nodiscard]] Result<std::unique_ptr<NodeStream>> Open(Access access) override;

 private:
  const M360Entry* entry_ = nullptr;
};

}  // namespace rex::filesystem
