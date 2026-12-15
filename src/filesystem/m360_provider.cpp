// SPDX-License-Identifier: 0BSD
/**
 * @file        filesystem/m360_provider.cpp
 * @brief       Read-only VFS provider backed by one or more layered .m360 archives
 *
 * @license     0BSD / BSD 3-Clause License
 */

#include "filesystem/m360_provider.h"

#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/mount.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/string/path.h>
#include <rex/string/text.h>

namespace rex::filesystem {

namespace {

constexpr u32 kM360SectorSize = 2048;

class M360Stream final : public NodeStream {
 public:
  M360Stream(std::shared_ptr<M360Archive> archive, const M360Entry* entry, std::string path)
      : archive_(std::move(archive)), entry_(entry), path_(std::move(path)) {}

  [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
    if (!entry_ || !archive_) {
      return Err<size_t>(
          BuildError(FileSystemError::kIsDirectory, std::format("'{}' is a directory", path_)));
    }
    return archive_->ReadSlice(*entry_, offset, buffer);
  }

 private:
  std::shared_ptr<M360Archive> archive_;
  const M360Entry* entry_;
  std::string path_;
};

MountEntry MakeReadOnly(MountEntry entry) {
  entry.flags &= ~MountFlags::kWritable;
  return entry;
}

// Fills `parts` (cleared first) so BuildTree reuses one vector across every TOC entry.
void SplitForwardPath(std::string_view path, std::vector<std::string_view>& parts) {
  parts.clear();
  size_t pos = 0;
  while (pos < path.size()) {
    const size_t slash = path.find('/', pos);
    if (slash == std::string_view::npos) {
      parts.push_back(path.substr(pos));
      break;
    }
    parts.push_back(path.substr(pos, slash - pos));
    pos = slash + 1;
  }
}

}  // namespace

M360Provider::M360Provider(Key, MountEntry entry, std::vector<std::shared_ptr<M360Archive>> archives)
    : Provider(MakeReadOnly(std::move(entry))), archives_(std::move(archives)) {}

Result<std::unique_ptr<Provider>> M360Provider::Create(const MountEntry& entry) {
  REX_TRY(std::shared_ptr<M360Archive> archive, M360Archive::Open(entry.source));
  return CreateFromArchive(entry, std::move(archive));
}

Result<std::unique_ptr<Provider>> M360Provider::CreateFromArchive(
    const MountEntry& entry, std::shared_ptr<M360Archive> archive) {
  if (!archive) {
    return Err<std::unique_ptr<Provider>>(
        BuildError(FileSystemError::kCorrupt, "M360Provider given null archive"));
  }
  std::vector<std::shared_ptr<M360Archive>> list;
  list.push_back(std::move(archive));
  return CreateFromArchives(entry, std::move(list));
}

Result<std::unique_ptr<Provider>> M360Provider::CreateFromArchives(
    const MountEntry& entry, std::vector<std::shared_ptr<M360Archive>> archives) {
  if (archives.empty()) {
    return Err<std::unique_ptr<Provider>>(
        BuildError(FileSystemError::kCorrupt, "M360Provider given no archives"));
  }
  for (const auto& a : archives) {
    if (!a) {
      return Err<std::unique_ptr<Provider>>(
          BuildError(FileSystemError::kCorrupt, "M360Provider given null archive layer"));
    }
  }
  const std::string_view slice = entry.mount_slice.empty() ? std::string_view("game")
                                                           : std::string_view(entry.mount_slice);
  auto provider = std::make_unique<M360Provider>(Key{}, entry, std::move(archives));
  provider->root_ = std::make_unique<M360ProviderNode>(*provider, nullptr, std::string());
  REX_TRY_VOID(provider->BuildTree(slice));
  return std::unique_ptr<Provider>(std::move(provider));
}

Result<void> M360Provider::BuildTree(std::string_view mount_slice) {
  for (size_t layer_idx = 0; layer_idx < archives_.size(); ++layer_idx) {
    const std::shared_ptr<M360Archive>& archive = archives_[layer_idx];
    const std::vector<const M360Entry*> entries = archive->EntriesForMount(mount_slice);
    std::vector<std::string_view> parts;
    for (const M360Entry* entry : entries) {
      SplitForwardPath(entry->path, parts);
      if (parts.empty()) {
        continue;
      }
      Node* parent = root_.get();
      for (size_t i = 0; i + 1 < parts.size(); ++i) {
        Node* child = parent->GetChild(parts[i]);
        if (!child) {
          child = parent->AddChild(std::make_unique<M360ProviderNode>(
              *this, parent, string::utf8_join_guest_paths(parent->GetPath(), parts[i])));
        } else if (!child->IsDirectory()) {
          return Err(BuildError(
              FileSystemError::kCorrupt,
              std::format("M360 mount '{}' path collision at '{}'", mount_slice, entry->path)));
        }
        parent = child;
      }
      const std::string_view leaf = parts.back();
      if (Node* existing = parent->GetChild(leaf)) {
        if (existing->IsDirectory()) {
          return Err(BuildError(
              FileSystemError::kCorrupt,
              std::format("M360 mount '{}' file collides with directory '{}'", mount_slice,
                          entry->path)));
        }
        if (layer_idx == 0) {
          REXFS_WARN("M360 mount '{}' skipping duplicate case-insensitive entry '{}'", mount_slice,
                     entry->path);
        } else {
          // Higher-priority sidecar layer overrides base/earlier layer entry.
          static_cast<M360ProviderNode*>(existing)->OverrideEntry(archive, *entry);
        }
        continue;
      }
      parent->AddChild(std::make_unique<M360ProviderNode>(
          *this, parent, string::utf8_join_guest_paths(parent->GetPath(), leaf), archive, *entry));
    }
  }
  return Ok();
}

VolumeStat M360Provider::GetVolume() const {
  u64 total_bytes = 0;
  for (const auto& archive : archives_) {
    total_bytes += archive->GetTotalSize();
  }
  const u32 total_sectors =
      static_cast<u32>(std::min<u64>(total_bytes / kM360SectorSize, 0xFFFFFFFFu));
  return {"M360", 0, 255, total_sectors, 0, 1, kM360SectorSize};
}

M360ProviderNode::M360ProviderNode(M360Provider& provider, Node* parent, std::string path)
    : Node(provider, parent, std::move(path)), archive_(nullptr), entry_(nullptr) {
  info_.attributes = FileAttributes::kDirectory | FileAttributes::kReadOnly;
  info_.size = 0;
  info_.allocation_size = 0;
}

M360ProviderNode::M360ProviderNode(M360Provider& provider, Node* parent, std::string path,
                                   std::shared_ptr<M360Archive> archive, const M360Entry& entry)
    : Node(provider, parent, std::move(path)), archive_(std::move(archive)), entry_(&entry) {
  info_.attributes = FileAttributes::kReadOnly;
  info_.size = entry.size;
  info_.allocation_size =
      entry.size == 0
          ? 0
          : RoundUpNonZero(entry.size, u64{archive_->GetMetadata().payload_align});
}

void M360ProviderNode::OverrideEntry(std::shared_ptr<M360Archive> archive, const M360Entry& entry) {
  archive_ = std::move(archive);
  entry_ = &entry;
  info_.size = entry.size;
  info_.allocation_size =
      entry.size == 0
          ? 0
          : RoundUpNonZero(entry.size, u64{archive_->GetMetadata().payload_align});
}

Result<std::unique_ptr<NodeStream>> M360ProviderNode::Open(Access access) {
  (void)access;
  return std::unique_ptr<NodeStream>(
      std::make_unique<M360Stream>(archive_, entry_, info_.absolute_path));
}

}  // namespace rex::filesystem
