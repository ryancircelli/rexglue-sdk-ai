#include "filesystem/file_system.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <optional>
#include <system_error>
#include <utility>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/filesystem/mount.h>
#include <rex/filesystem/directory.h>
#include <rex/filesystem/file.h>
#include <rex/logging/log_category.h>
#include <rex/result.h>
#include <rex/string/text.h>
#include <rex/string/path.h>

#include "filesystem/m360_archive.h"
#include "filesystem/m360_provider.h"
#include "filesystem/node_file.h"

namespace rex::filesystem {

namespace {

constexpr std::string_view kGamePartition = "\\Device\\Harddisk0\\Partition1";
constexpr std::string_view kUpdatePartition = "\\Device\\Harddisk0\\PartitionUpdate";
constexpr std::string_view kContentPartition = "\\Device\\Harddisk0\\PartitionContent";
constexpr std::string_view kHarddisk = "\\Device\\Harddisk0";
constexpr size_t kMaxLinkDepth = 64;

bool HasM360Extension(const std::filesystem::path& path) {
  return string::utf8_equal_case(string::PathToUTF8(path.extension()), ".m360");
}

Access ExpandAccess(Access access) {
  if (HasFlags(access, Access::kReadAccess)) {
    access |= Access::kReadData;
  }
  if (HasFlags(access, Access::kWriteAccess)) {
    access |= Access::kWriteData;
  }
  if (HasFlags(access, Access::kAllAccess)) {
    access |= Access::kReadData | Access::kWriteData;
  }
  return access;
}

bool StartsWithComponents(std::string_view path, std::string_view prefix) {
  // A mount written with its trailing separator (\Device\Content\5\) also covers its own root.
  if (prefix.ends_with('\\') && path.size() + 1 == prefix.size() &&
      string::utf8_starts_with_case(prefix, path)) {
    return true;
  }
  if (!string::utf8_starts_with_case(path, prefix)) {
    return false;
  }
  return path.size() == prefix.size() || prefix.ends_with('\\') || path[prefix.size()] == '\\';
}

// Same result as string::utf8_find_base_guest_path, as a view into path.
std::string_view BasePath(std::string_view path) {
  size_t end = path.size();
  while (end > 0 && path[end - 1] == '\\') {
    --end;
  }
  if (end == 0) {
    return {};
  }
  const size_t sep = path.rfind('\\', end - 1);
  if (sep == std::string_view::npos) {
    return {};
  }
  size_t base_end = sep;
  while (base_end > 0 && path[base_end - 1] == '\\') {
    --base_end;
  }
  if (base_end == 0) {
    return {};
  }
  // A volume root such as "D:" keeps its separator.
  return path[base_end - 1] == ':' ? path.substr(0, sep + 1) : path.substr(0, base_end);
}

}  // namespace

// Inline room for any real guest path; longer ones spill to the heap.
struct FileSystem::PathScratch {
  class Buffer {
   public:
    /** Returns room for n bytes, valid until the next call. */
    char* Reserve(size_t n) {
      if (n <= inline_.size()) {
        return inline_.data();
      }
      heap_.resize(n);
      return heap_.data();
    }

    /** Stores a, then b, and returns the joined view. Neither may view this buffer. */
    std::string_view Assign(std::string_view a, std::string_view b = {}) {
      char* out = Reserve(a.size() + b.size());
      std::copy(a.begin(), a.end(), out);
      std::copy(b.begin(), b.end(), out + a.size());
      return {out, a.size() + b.size()};
    }

   private:
    std::array<char, 512> inline_;
    std::string heap_;
  };

  /**
   * Canonicalizes like string::utf8_canonicalize_guest_path (split on / and \, drop ".", ".."
   * never pops a "x:" device, rooted only by a leading \) without a vector or string per call.
   */
  std::string_view Canonicalize(std::string_view path) {
    constexpr size_t kMaxParts = 64;
    if (path.empty()) {
      return {};
    }
    std::array<std::string_view, kMaxParts> parts;
    size_t count = 0;
    for (size_t pos = 0; pos < path.size();) {
      size_t end = path.find_first_of("\\/", pos);
      if (end == std::string_view::npos) {
        end = path.size();
      }
      const std::string_view part = path.substr(pos, end - pos);
      pos = end + 1;
      if (part.empty() || part == ".") {
        continue;
      }
      if (part == "..") {
        if (count > 0 && !parts[count - 1].ends_with(':')) {
          --count;
        }
        continue;
      }
      if (count == kMaxParts) {
        // shortcut: absurdly deep paths take the allocating canonicalizer.
        return canonical_.Assign(string::utf8_canonicalize_guest_path(path));
      }
      parts[count++] = part;
    }
    const bool rooted = path.front() == '\\';
    size_t size = rooted ? 1 : 0;
    for (size_t i = 0; i < count; ++i) {
      size += parts[i].size() + (i > 0 ? 1 : 0);
    }
    char* out = canonical_.Reserve(size);
    char* cursor = out;
    if (rooted) {
      *cursor++ = '\\';
    }
    for (size_t i = 0; i < count; ++i) {
      if (i > 0) {
        *cursor++ = '\\';
      }
      cursor = std::copy(parts[i].begin(), parts[i].end(), cursor);
    }
    return {out, size};
  }

  Buffer canonical_;
  Buffer link_a_;
  Buffer link_b_;
};

Result<FileSystem::Resolved> FileSystem::ResolveMount(std::string_view path, PathScratch& scratch,
                                                      bool log_missing) const {
  return ResolveCanonical(scratch.Canonicalize(path), scratch, log_missing);
}

Result<FileSystem::Resolved> FileSystem::ResolveCanonical(std::string_view resolved,
                                                          PathScratch& scratch,
                                                          bool log_missing) const {
  const std::string_view original = resolved;
  for (size_t depth = 0;; ++depth) {
    const auto link = std::ranges::find_if(
        links_, [&](const auto& entry) { return StartsWithComponents(resolved, entry.first); });
    if (link == links_.end()) {
      break;
    }
    if (depth == kMaxLinkDepth) {
      return Err<Resolved>(BuildError(FileSystemError::kInvalidPath,
                                      std::format("links of '{}' do not end", original)));
    }
    // Ping-pong between two buffers: the target is built from a view of the other one.
    PathScratch::Buffer& dest = depth % 2 == 0 ? scratch.link_a_ : scratch.link_b_;
    resolved = dest.Assign(link->second, resolved.size() > link->first.size()
                                             ? resolved.substr(link->first.size())
                                             : std::string_view());
  }
  // Longest mount wins, so a mount under Harddisk0 is not swallowed by the Harddisk0 null mount.
  auto provider = providers_.end();
  for (auto it = providers_.begin(); it != providers_.end(); ++it) {
    if (StartsWithComponents(resolved, (*it)->GetMountPath()) &&
        (provider == providers_.end() ||
         (*it)->GetMountPath().size() > (*provider)->GetMountPath().size())) {
      provider = it;
    }
  }
  if (provider == providers_.end()) {
    if (log_missing) {
      REXFS_ERROR("no mount covers '{}'", original);
    }
    return Err<Resolved>(
        BuildError(FileSystemError::kNoMount, std::format("no mount covers '{}'", original)));
  }
  const size_t mount_size = (*provider)->GetMountPath().size();
  return Resolved{provider->get(),
                  resolved.size() > mount_size ? resolved.substr(mount_size) : std::string_view()};
}

Result<Node*> FileSystem::ResolveNode(std::string_view path) const {
  PathScratch scratch;
  return ResolveNodeCanonical(scratch.Canonicalize(path));
}

Result<Node*> FileSystem::ResolveNodeCanonical(std::string_view path) const {
  PathScratch scratch;
  REX_TRY(Resolved resolved, ResolveCanonical(path, scratch));
  Node* node = resolved.provider->Resolve(resolved.relative);
  if (!node) {
    REXFS_DEBUG("'{}' is not on mount '{}'", path, resolved.provider->GetMountPath());
    const std::string_view folder = BasePath(resolved.relative);
    Node* parent =
        folder.empty() ? &resolved.provider->GetRoot() : resolved.provider->Resolve(folder);
    const FileSystemError code = parent && parent->IsDirectory() ? FileSystemError::kNotFound
                                                                 : FileSystemError::kPathNotFound;
    return Err<Node*>(BuildError(code, std::format("'{}' does not exist", path)));
  }
  REXFS_TRACE("'{}' resolves to '{}'", path, node->GetAbsolutePath());
  return node;
}

void FileSystem::WaitUnlocked() {
  std::lock_guard lock(mutex_);
  for (const auto& provider : providers_) {
    std::lock_guard provider_lock(provider->GetMutex());
  }
}

std::unique_lock<std::recursive_mutex> FileSystem::LockMount(std::string_view path) const {
  PathScratch scratch;
  auto resolved = ResolveMount(path, scratch, false);
  if (!resolved) {
    return {};
  }
  return std::unique_lock(resolved->provider->GetMutex());
}

Result<Node*> FileSystem::CreatePath(Node* root, std::string_view path, FileAttributes attributes) {
  Provider* provider = nullptr;
  std::string relative;
  if (root) {
    relative = path;
  } else {
    PathScratch scratch;
    REX_TRY(Resolved resolved, ResolveMount(path, scratch));
    provider = resolved.provider;
    relative = std::string(resolved.relative);
  }
  const std::vector<std::string_view> parts = string::utf8_split_path(relative);
  if (parts.empty()) {
    return Err<Node*>(
        BuildError(FileSystemError::kInvalidPath, std::format("'{}' names a mount root", path)));
  }
  Node* parent = root ? root : &provider->GetRoot();
  std::string partial;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    partial = string::utf8_join_guest_paths(partial, parts[i]);
    Node* child = provider ? provider->Resolve(partial) : parent->GetChild(parts[i]);
    if (!child) {
      REX_TRY(child, parent->CreateChild(parts[i], FileAttributes::kDirectory));
    }
    parent = child;
  }
  return parent->CreateChild(parts.back(), attributes);
}

Result<Opened> FileSystem::OpenFrom(Node* root, std::string_view requested,
                                    const OpenOptions& options, bool retried) {
  std::lock_guard lock(mutex_);
  PathScratch canonical_scratch;
  const std::string_view path = canonical_scratch.Canonicalize(requested);
  // One mount walk serves the lock and, below, both the parent and the node lookup.
  PathScratch mount_scratch;
  std::unique_lock<std::recursive_mutex> mount_lock;
  std::optional<Resolved> mount;
  if (root) {
    mount_lock = std::unique_lock(root->GetProvider().GetMutex());
  } else if (auto resolved_mount = ResolveCanonical(path, mount_scratch, false)) {
    mount = *resolved_mount;
    mount_lock = std::unique_lock(mount->provider->GetMutex());
  }
  Access access = ExpandAccess(options.access);
  auto not_found = [&] {
    return Err<Opened>(
        BuildError(FileSystemError::kNotFound, std::format("'{}' does not exist", path)));
  };
  auto path_not_found = [&] {
    return Err<Opened>(BuildError(FileSystemError::kPathNotFound,
                                  std::format("a folder of '{}' does not exist", path)));
  };

  Node* parent = nullptr;
  Node* node = nullptr;
  const std::string_view base = BasePath(path);
  // Strictly below its mount, the parent is on the same mount: no further mount walks needed.
  Node* fast_parent = nullptr;
  if (!root && mount && !mount->relative.empty() && !base.empty()) {
    const std::string_view parent_relative = BasePath(mount->relative);
    fast_parent = parent_relative.empty() ? &mount->provider->GetRoot()
                                          : mount->provider->Resolve(parent_relative);
  }
  if (root) {
    Provider& provider = root->GetProvider();
    parent = base.empty() ? root
                          : provider.Resolve(string::utf8_join_guest_paths(root->GetPath(), base));
    if (!parent || !parent->IsDirectory()) {
      return path_not_found();
    }
    node = provider.Resolve(string::utf8_join_guest_paths(root->GetPath(), path));
  } else if (fast_parent) {
    parent = fast_parent;
    if (!parent->IsDirectory()) {
      return path_not_found();
    }
    node = mount->provider->Resolve(mount->relative);
  } else {
    if (!base.empty()) {
      auto resolved_parent = ResolveNodeCanonical(base);
      if (!resolved_parent) {
        const bool missing = CodeOf(resolved_parent.error()) == FileSystemError::kNotFound;
        return missing ? path_not_found() : Err<Opened>(resolved_parent.error());
      }
      parent = *resolved_parent;
      if (!parent->IsDirectory()) {
        return path_not_found();
      }
    }
    if (auto resolved = ResolveNodeCanonical(path)) {
      node = *resolved;
    }
  }

  if (node) {
    if (node->IsDirectory() && options.require_file) {
      return Err<Opened>(
          BuildError(FileSystemError::kIsDirectory, std::format("'{}' is a directory", path)));
    }
    if (parent && parent->HasChildVanished(*node)) {
      parent->RemoveChild(*node);
      node = nullptr;
    }
  }

  switch (options.disposition) {
    case Disposition::kOpen:
    case Disposition::kOverwrite:
      if (!node) {
        return not_found();
      }
      break;
    case Disposition::kCreate:
      if (node) {
        return Err<Opened>(BuildError(FileSystemError::kExists, std::format("'{}' exists", path)));
      }
      break;
    default:
      break;
  }

  const bool wants_write =
      HasFlags(access, Access::kWriteData) || HasFlags(access, Access::kAppendData);
  if (wants_write && ((parent && parent->IsReadOnly()) || (node && node->IsReadOnly()))) {
    REXFS_WARN("'{}' is read only, opening it for read", path);
    access = Access::kReadAccess | Access::kReadData;
  }

  auto replace = [&](OpenAction replaced) -> Result<OpenAction> {
    if (!node->Truncate()) {
      if (!node->Delete()) {
        return Err<OpenAction>(
            BuildError(FileSystemError::kAccessDenied, std::format("cannot replace '{}'", path)));
      }
      node = nullptr;
    }
    return replaced;
  };

  OpenAction action = OpenAction::kCreated;
  if (node) {
    switch (options.disposition) {
      case Disposition::kCreate:
        std::unreachable();
      case Disposition::kSupersede: {
        REX_TRY(action, replace(OpenAction::kSuperseded));
        break;
      }
      case Disposition::kOpen:
      case Disposition::kOpenIf:
        action = OpenAction::kOpened;
        break;
      case Disposition::kOverwrite:
      case Disposition::kOverwriteIf: {
        REX_TRY(action, replace(OpenAction::kOverwritten));
        break;
      }
    }
  }

  if (!node) {
    const FileAttributes attributes =
        options.create_directory ? FileAttributes::kDirectory : FileAttributes::kNormal;
    auto created = CreatePath(root, path, attributes);
    if (!created) {
      const bool exists = CodeOf(created.error()) == FileSystemError::kExists;
      if (exists && options.disposition != Disposition::kCreate && !retried) {
        return OpenFrom(root, requested, options, true);
      }
      return Err<Opened>(
          BuildError(exists ? FileSystemError::kExists : FileSystemError::kAccessDenied,
                     created.error().message));
    }
    node = *created;
  }

  REX_TRY(std::unique_ptr<NodeStream> stream, node->Open(access));
  return Opened{std::make_unique<NodeFile>(*node, access, std::move(stream)), action};
}

Result<void> FileSystem::Mount(const MountEntry& entry) {
  std::lock_guard lock(mutex_);
  if (std::ranges::any_of(providers_, [&](const auto& p) {
        return string::utf8_equal_case(p->GetMountPath(), entry.path);
      })) {
    return Err(
        BuildError(FileSystemError::kMountExists, std::format("'{}' is mounted", entry.path)));
  }
  REX_TRY(std::unique_ptr<Provider> provider, CreateProvider(entry));
  providers_.push_back(std::move(provider));
  REXFS_DEBUG("mounted '{}' at '{}'", string::PathToUTF8(entry.source), entry.path);
  return Ok();
}

Result<void> FileSystem::Remount(const MountEntry& entry) {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find_if(providers_, [&](const auto& p) {
    return string::utf8_equal_case(p->GetMountPath(), entry.path);
  });
  if (it == providers_.end()) {
    return Err(
        BuildError(FileSystemError::kNoMount, std::format("'{}' is not mounted", entry.path)));
  }
  REX_TRY(std::unique_ptr<Provider> provider, CreateProvider(entry));
  // Open files hold a shared_ptr to the old provider, so they keep working.
  *it = std::move(provider);
  REXFS_INFO("remounted '{}' at '{}'", string::PathToUTF8(entry.source), entry.path);
  return Ok();
}

Result<void> FileSystem::Unmount(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find_if(
      providers_, [&](const auto& p) { return string::utf8_equal_case(p->GetMountPath(), path); });
  if (it == providers_.end()) {
    return Err(BuildError(FileSystemError::kNoMount, std::format("'{}' is not mounted", path)));
  }
  REXFS_DEBUG("unmounted '{}'", path);
  providers_.erase(it);
  return Ok();
}

std::vector<MountEntry> FileSystem::GetMounts() const {
  std::lock_guard lock(mutex_);
  std::vector<MountEntry> result;
  result.reserve(providers_.size());
  for (const auto& provider : providers_) {
    result.push_back(provider->GetEntry());
  }
  return result;
}

Result<void> FileSystem::Link(std::string_view link, std::string_view target) {
  std::lock_guard lock(mutex_);
  if (std::ranges::any_of(
          links_, [&](const auto& entry) { return string::utf8_equal_case(entry.first, link); })) {
    return Err(BuildError(FileSystemError::kExists, std::format("link '{}' exists", link)));
  }
  links_.emplace_back(link, target);
  REXFS_DEBUG("linked '{}' to '{}'", link, target);
  return Ok();
}

Result<void> FileSystem::Unlink(std::string_view link) {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find_if(
      links_, [&](const auto& entry) { return string::utf8_equal_case(link, entry.first); });
  if (it == links_.end()) {
    return Err(BuildError(FileSystemError::kNotFound, std::format("no link '{}'", link)));
  }
  REXFS_DEBUG("unlinked '{}' from '{}'", it->first, it->second);
  links_.erase(it);
  return Ok();
}

std::optional<std::string> FileSystem::FindLink(std::string_view path) const {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find_if(
      links_, [&](const auto& entry) { return StartsWithComponents(path, entry.first); });
  if (it == links_.end()) {
    return std::nullopt;
  }
  return it->second;
}

Result<void> FileSystem::ConfigureStandardMounts(const std::filesystem::path& game_root,
                                                 const std::filesystem::path& update_root,
                                                 MountFlags game_flags) {
  std::lock_guard lock(mutex_);
  Clear();
  std::error_code ec;
  const std::filesystem::path game_path = std::filesystem::absolute(game_root, ec);
  if (game_root.empty()) {
    return Err(BuildError(FileSystemError::kNotFound, "game_data_root is empty"));
  }
  std::vector<std::shared_ptr<M360Archive>> m360_archives;
  const auto any_m360_has_mount = [&](std::string_view slice) {
    return std::ranges::any_of(m360_archives,
                               [&](const auto& a) { return a->HasMount(slice); });
  };
  if (std::filesystem::is_directory(game_path, ec)) {
    REX_TRY_VOID(Mount(
        {std::string(kGamePartition), ProviderType::kHostDirectory, game_path, game_flags, {}}));
  } else if (std::filesystem::is_regular_file(game_path, ec)) {
    if (M360Archive::IsM360File(game_path) || HasM360Extension(game_path)) {
      REX_TRY(std::shared_ptr<M360Archive> base_archive, M360Archive::Open(game_path));
      m360_archives.push_back(std::move(base_archive));
      for (const std::filesystem::path& sidecar : M360Archive::FindSidecarLayers(game_path)) {
        REX_TRY(std::shared_ptr<M360Archive> layer, M360Archive::Open(sidecar));
        REXFS_INFO("layering sidecar M360 '{}' on top of '{}'", string::PathToUTF8(sidecar),
                   string::PathToUTF8(game_path));
        m360_archives.push_back(std::move(layer));
      }
      if (!any_m360_has_mount("game")) {
        return Err(BuildError(FileSystemError::kCorrupt,
                              std::format("M360 '{}' has no 'game' mount entries",
                                          string::PathToUTF8(game_path))));
      }
      MountEntry game_entry{std::string(kGamePartition), ProviderType::kM360Archive, game_path,
                            MountFlags::kNone,           {},                         "game"};
      REX_TRY(std::unique_ptr<Provider> game_provider,
              M360Provider::CreateFromArchives(game_entry, m360_archives));
      providers_.push_back(std::move(game_provider));
    } else {
      REX_TRY_VOID(Mount({std::string(kGamePartition), ProviderType::kDiscImage, game_path,
                          MountFlags::kNone, {}}));
    }
  } else {
    return Err(BuildError(
        FileSystemError::kNotFound,
        std::format("game_data_root '{}' does not exist", string::PathToUTF8(game_root))));
  }
  REX_TRY_VOID(Link("game:", kGamePartition));
  REX_TRY_VOID(Link("d:", kGamePartition));

  bool update_mounted = false;
  if (!update_root.empty()) {
    const std::filesystem::path update_path = std::filesystem::absolute(update_root, ec);
    if (std::filesystem::exists(update_path, ec)) {
      if (auto mounted = Mount({std::string(kUpdatePartition),
                                ProviderType::kHostDirectory,
                                update_path,
                                MountFlags::kNone,
                                {}})) {
        REX_TRY_VOID(Link("update:", kUpdatePartition));
        update_mounted = true;
      } else {
        REXFS_WARN("update_data_root is not mounted, {}", mounted.error().message);
      }
    }
  }
  if (!update_mounted && any_m360_has_mount("update")) {
    MountEntry update_entry{std::string(kUpdatePartition), ProviderType::kM360Archive, game_path,
                            MountFlags::kNone,             {},                         "update"};
    REX_TRY(std::unique_ptr<Provider> update_provider,
            M360Provider::CreateFromArchives(update_entry, m360_archives));
    providers_.push_back(std::move(update_provider));
    REX_TRY_VOID(Link("update:", kUpdatePartition));
  }

  if (any_m360_has_mount("content")) {
    MountEntry content_entry{std::string(kContentPartition), ProviderType::kM360Archive, game_path,
                             MountFlags::kNone,              {},                         "content"};
    REX_TRY(std::unique_ptr<Provider> content_provider,
            M360Provider::CreateFromArchives(content_entry, m360_archives));
    providers_.push_back(std::move(content_provider));
    REX_TRY_VOID(Link("content:", kContentPartition));
  }

  return Mount({std::string(kHarddisk),
                ProviderType::kNull,
                {},
                MountFlags::kWritable,
                {"\\Partition0", "\\Cache0", "\\Cache1"}});
}

void FileSystem::Clear() {
  std::lock_guard lock(mutex_);
  providers_.clear();
  links_.clear();
}

Result<Opened> FileSystem::Open(std::string_view path, const OpenOptions& options) {
  return OpenFrom(nullptr, path, options);
}

Result<Opened> FileSystem::OpenRelative(IFile& root, std::string_view path,
                                        const OpenOptions& options) {
  auto* file = dynamic_cast<NodeFile*>(&root);
  if (!file) {
    return Err<Opened>(BuildError(FileSystemError::kInvalidPath,
                                  "the root file was not opened by this mount table"));
  }
  return OpenFrom(&file->GetNode(), path, options);
}

Result<FileStat> FileSystem::Stat(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  REX_TRY(Node * node, ResolveNode(path));
  // Writes do not update the tree; refresh sizes on writable mounts (saves), like Xenia.
  if (!node->IsReadOnly()) {
    node->Refresh();
  }
  return node->GetInfo();
}

Result<std::unique_ptr<IDirectory>> FileSystem::List(std::string_view path,
                                                     std::string_view pattern) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  REX_TRY(Node * node, ResolveNode(path));
  if (!node->IsDirectory()) {
    return Err<std::unique_ptr<IDirectory>>(
        BuildError(FileSystemError::kNotDirectory, std::format("'{}' is not a directory", path)));
  }
  return std::unique_ptr<IDirectory>(std::make_unique<NodeDirectory>(*node, pattern));
}

Result<void> FileSystem::CreateDirectories(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  if (auto node = ResolveNode(path)) {
    if (!(*node)->IsDirectory()) {
      return Err(BuildError(FileSystemError::kNotDirectory, std::format("'{}' is a file", path)));
    }
    return Ok();
  }
  REX_TRY_VOID(CreatePath(nullptr, path, FileAttributes::kDirectory));
  return Ok();
}

Result<void> FileSystem::Remove(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  REX_TRY(Node * node, ResolveNode(path));
  return node->Delete();
}

Result<void> FileSystem::Rename(std::string_view from, std::string_view to, bool replace_existing) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(from);
  REX_TRY(Node * node, ResolveNode(from));
  return Move(*node, to, replace_existing, nullptr);
}

Result<void> FileSystem::Rename(IFile& file, std::string_view to, bool replace_existing,
                                IFile* root) {
  std::lock_guard lock(mutex_);
  Node& node = static_cast<NodeFile&>(file).GetNode();
  const std::unique_lock mount_lock(node.GetProvider().GetMutex());
  return Move(node, to, replace_existing,
              root ? &static_cast<NodeFile*>(root)->GetNode() : nullptr);
}

Result<void> FileSystem::Move(Node& node, std::string_view to, bool replace_existing, Node* root) {
  const std::string target = string::utf8_canonicalize_guest_path(to);
  const std::string base = string::utf8_find_base_guest_path(target);
  const std::string name(string::utf8_find_name_from_guest_path(target));
  Node* parent = nullptr;
  if (root) {
    parent =
        base.empty()
            ? root
            : root->GetProvider().Resolve(string::utf8_join_guest_paths(root->GetPath(), base));
  } else if (base.empty()) {
    parent = node.GetParent();
  } else {
    PathScratch scratch;
    REX_TRY(Resolved resolved, ResolveMount(base, scratch));
    if (resolved.provider != &node.GetProvider()) {
      return Err(
          BuildError(FileSystemError::kNotSameDevice,
                     std::format("'{}' is not on the mount of '{}'", to, node.GetAbsolutePath())));
    }
    parent = resolved.provider->Resolve(resolved.relative);
  }
  if (root && &root->GetProvider() != &node.GetProvider()) {
    return Err(
        BuildError(FileSystemError::kNotSameDevice,
                   std::format("'{}' is not on the mount of '{}'", to, node.GetAbsolutePath())));
  }
  if (!parent || !parent->IsDirectory()) {
    return Err(BuildError(FileSystemError::kNotFound,
                          std::format("the folder of '{}' does not exist", to)));
  }
  if (name.empty()) {
    return Err(BuildError(FileSystemError::kInvalidPath, std::format("'{}' has no name", to)));
  }
  return node.MoveTo(*parent, name, replace_existing);
}

Result<VolumeStat> FileSystem::GetVolume(std::string_view path) {
  std::lock_guard lock(mutex_);
  PathScratch scratch;
  REX_TRY(Resolved resolved, ResolveMount(path, scratch));
  return resolved.provider->GetVolume();
}

}  // namespace rex::filesystem
