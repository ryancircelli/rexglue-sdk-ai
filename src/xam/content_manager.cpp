/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>

#include <format>

#include <rex/filesystem/mount.h>
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/types/content.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/kernel/module.h>
#include <rex/string/text.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/object/object_table.h>
#include <rex/xam/app_manager.h>
#include <rex/xam/device.h>
#include <rex/xam/user_profile.h>
#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object.h>

#include "xam/content_manager.h"
#include <rex/kernel/types/xex.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/filesystem/file_system_factory.h>

namespace rex::xam {

ContentPackage::ContentPackage(filesystem::IFileSystem& file_system, u32 device_index,
                               const std::string_view root_name,
                               const kernel::XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path)
    : file_system_(file_system), root_name_(root_name), package_path_(package_path), license_(0) {
  device_index_ = device_index;
  content_data_ = data;

  auto* fs = &file_system_;
  const std::string utf8_path = rex::string::PathToUTF8(package_path);
  if (rex::string::utf8_starts_with_case(utf8_path, "\\Device\\")) {
    owns_mount_ = false;
    device_path_ = utf8_path;
  } else {
    owns_mount_ = true;
    device_path_ = std::format("\\Device\\Content\\{0}\\", device_index);
    std::error_code ec;
    const bool folder = std::filesystem::is_directory(package_path, ec);
    filesystem::MountEntry entry;
    entry.path = device_path_;
    entry.type = folder ? filesystem::ProviderType::kHostDirectory : filesystem::ProviderType::kSTFS;
    entry.source = package_path;
    entry.flags = folder ? filesystem::MountFlags::kWritable : filesystem::MountFlags::kNone;
    if (auto mounted = fs->Mount(entry); !mounted) {
      REXSYS_WARN("content package '{}' is not mounted, {}", utf8_path, mounted.error().message);
    }
  }
  if (auto linked = fs->Link(root_name_ + ":", device_path_); !linked) {
    REXSYS_WARN("content root '{}:' is not linked, {}", root_name_, linked.error().message);
  }
}

ContentPackage::~ContentPackage() {
  log::NoThrow(log::system, [this] {
    auto* fs = &file_system_;
    if (auto unlinked = fs->Unlink(root_name_ + ":"); !unlinked) {
      REXSYS_DEBUG("{}", unlinked.error().message);
    }
    if (owns_mount_) {
      if (auto unmounted = fs->Unmount(device_path_); !unmounted) {
        REXSYS_DEBUG("{}", unmounted.error().message);
      }
    }
  });
}

void ContentPackage::LoadPackageLicenseMask(const std::filesystem::path& header_path) {
  if (!std::filesystem::exists(header_path)) {
    return;
  }

  std::ifstream file(header_path, std::ios::binary);
  if (!file) {
    return;
  }

  std::error_code ec;
  auto file_size = std::filesystem::file_size(header_path, ec);
  if (ec || file_size < sizeof(kernel::XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    return;
  }

  file.seekg(sizeof(kernel::XCONTENT_AGGREGATE_DATA));
  file.read(reinterpret_cast<char*>(&license_), sizeof(license_));
}

void ContentPackage::LoadPackageLicenseMaskFromFileSystem(std::string_view guest_header_path) {
  auto opened = file_system_.Open(guest_header_path, {});
  if (!opened || !opened->file) {
    return;
  }
  const auto info = opened->file->GetInfo();
  if (info.size < sizeof(kernel::XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    return;
  }
  std::array<u8, sizeof(license_)> bytes{};
  auto read = opened->file->Read(bytes, sizeof(kernel::XCONTENT_AGGREGATE_DATA));
  if (read && *read == bytes.size()) {
    std::memcpy(&license_, bytes.data(), sizeof(license_));
  }
}

namespace {

constexpr std::string_view kGameUserContentDirName = "profile";

}  // namespace

ContentManager::ContentManager(const XAMTitle& title, rex::xam::UserProfile& user_profile)
    : title_(title), root_path_(title.user_data_root), user_profile_(user_profile) {}

ContentManager::~ContentManager() = default;

std::filesystem::path ContentManager::ResolvePackageRoot(u64 xuid,
                                                         rex::kernel::XContentType content_type,
                                                         u32 title_id) const {
  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }
  auto xuid_str = std::format("{:016X}", xuid);
  auto title_id_str = std::format("{:08X}", title_id);
  auto content_type_str = std::format("{:08X}", static_cast<u32>(content_type));

  // Layout is content_root/xuid/title_id/content_type/
  return detail::ResolveChain(root_path_, xuid_str, title_id_str, content_type_str);
}

std::filesystem::path ContentManager::ResolvePackagePath(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;

  if (data.content_type == rex::kernel::XContentType::kMarketplaceContent) {
    used_xuid = 0;
  }

  auto package_root = ResolvePackageRoot(used_xuid, data.content_type, data.title_id);
  return rex::platform::ResolveEntryCase(package_root, data.GetFileName());
}

std::filesystem::path ContentManager::ResolvePackageHeaderPath(
    const std::string_view file_name, u64 xuid, u32 title_id,
    rex::kernel::XContentType content_type) const {
  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }

  if (content_type == rex::kernel::XContentType::kMarketplaceContent) {
    xuid = 0;
  }

  auto xuid_str = std::format("{:016X}", xuid);
  auto title_id_str = std::format("{:08X}", title_id);
  auto content_type_str = std::format("{:08X}", static_cast<u32>(content_type));
  std::string final_name = std::string(file_name) + ".header";

  // Layout is content_root/xuid/title_id/Headers/content_type/filename.header
  return detail::ResolveChain(root_path_, xuid_str, title_id_str, detail::kGameContentHeaderDirName,
                              content_type_str, final_name);
}

std::filesystem::path ContentManager::ResolveHeaderPathFor(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  const u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
  return ResolvePackageHeaderPath(data.GetFileName(), used_xuid, data.title_id, data.content_type);
}

std::optional<std::string> ContentManager::ResolveVirtualPackageRoot(
    u64 xuid, rex::kernel::XContentType content_type, u32 title_id) const {
  const std::optional<std::string> content_root = title_.file_system.FindLink("content:");
  if (!content_root || content_root->empty()) {
    return std::nullopt;
  }
  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }
  return std::format("{}\\{:016X}\\{:08X}\\{:08X}", *content_root, xuid, title_id,
                     static_cast<u32>(content_type));
}

std::optional<std::string> ContentManager::ResolveVirtualPackagePath(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
  if (data.content_type == rex::kernel::XContentType::kMarketplaceContent) {
    used_xuid = 0;
  }
  const auto root = ResolveVirtualPackageRoot(used_xuid, data.content_type, data.title_id);
  if (!root) {
    return std::nullopt;
  }
  return std::format("{}\\{}", *root, data.GetFileName());
}

std::optional<std::string> ContentManager::ResolveVirtualHeaderPath(
    const std::string_view file_name, u64 xuid, u32 title_id,
    rex::kernel::XContentType content_type) const {
  const std::optional<std::string> content_root = title_.file_system.FindLink("content:");
  if (!content_root || content_root->empty()) {
    return std::nullopt;
  }
  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }
  if (content_type == rex::kernel::XContentType::kMarketplaceContent) {
    xuid = 0;
  }
  return std::format("{}\\{:016X}\\{:08X}\\{}\\{:08X}\\{}.header", *content_root, xuid, title_id,
                     detail::kGameContentHeaderDirName, static_cast<u32>(content_type), file_name);
}

std::vector<kernel::XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(
    u32 device_id, u64 xuid, rex::kernel::XContentType content_type, u32 title_id) {
  std::vector<kernel::XCONTENT_AGGREGATE_DATA> result;
  std::vector<std::string> seen_names;

  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }

  auto package_root = ResolvePackageRoot(xuid, content_type, title_id);
  std::error_code ec;
  for (const auto& child : std::filesystem::directory_iterator(package_root, ec)) {
    if (!child.is_directory(ec)) {
      continue;
    }
    const std::filesystem::path name = child.path().filename();
    const std::string name_utf8 = rex::string::PathToUTF8(name);
    if (name_utf8.ends_with(".staging") || name_utf8.ends_with(".old")) {
      continue;  // Skip temporary staging or backup folders from interrupted saves.
    }
    if (!IsContentEnabled(title_id, content_type, name_utf8)) {
      continue;
    }
    seen_names.push_back(name_utf8);

    kernel::XCONTENT_AGGREGATE_DATA content_data{};
    if (auto header = ReadContentHeaderFile(name_utf8, xuid, title_id, content_type)) {
      result.emplace_back(*header);
    } else {
      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.SetDisplayName(rex::string::PathToUTF16(name));
      content_data.SetFileName(name_utf8);
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(content_data);
    }
  }

  if (const auto virtual_root = ResolveVirtualPackageRoot(xuid, content_type, title_id)) {
    if (auto listing = title_.file_system.List(*virtual_root, "")) {
      while (auto entry = (*listing)->Next()) {
        if (!filesystem::HasFlags(entry->attributes, filesystem::FileAttributes::kDirectory)) {
          continue;
        }
        const std::string& name_utf8 = entry->name;
        if (name_utf8.ends_with(".staging") || name_utf8.ends_with(".old")) {
          continue;
        }
        if (std::ranges::any_of(seen_names, [&](const std::string& existing) {
              return rex::string::utf8_equal_case(existing, name_utf8);
            })) {
          continue;
        }
        if (!IsContentEnabled(title_id, content_type, name_utf8)) {
          continue;
        }
        seen_names.push_back(name_utf8);

        if (auto header = ReadContentHeaderFile(name_utf8, xuid, title_id, content_type)) {
          if (header->device_id == 0) {
            header->device_id = device_id;
          }
          result.emplace_back(*header);
        } else {
          kernel::XCONTENT_AGGREGATE_DATA content_data{};
          content_data.device_id = device_id;
          content_data.content_type = content_type;
          content_data.SetDisplayName(rex::string::ToUTF16(name_utf8));
          content_data.SetFileName(name_utf8);
          content_data.title_id = title_id;
          content_data.xuid = xuid;
          result.emplace_back(content_data);
        }
      }
    }
  }

  return result;
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  if (std::filesystem::exists(package_path)) {
    if (const std::optional<std::filesystem::path> source = FindInPlaceSource(xuid, data)) {
      if (!std::filesystem::exists(*source)) {
        return nullptr;
      }
      package_path = *source;
    }
    return std::make_unique<ContentPackage>(title_.file_system, ++device_count_, root_name, data,
                                            package_path);
  }
  if (const auto virtual_path = ResolveVirtualPackagePath(xuid, data)) {
    if (auto stat = title_.file_system.Stat(*virtual_path);
        stat && filesystem::HasFlags(stat->attributes, filesystem::FileAttributes::kDirectory)) {
      return std::make_unique<ContentPackage>(title_.file_system, ++device_count_, root_name, data,
                                              rex::string::to_path(*virtual_path));
    }
  }
  return nullptr;
}

bool ContentManager::HasContent(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);
  if (!IsContentEnabled(title_id, data.content_type, data.GetFileName())) {
    return false;
  }
  auto path = ResolvePackagePath(xuid, data);
  if (std::filesystem::exists(path)) {
    return true;
  }
  if (const auto virtual_path = ResolveVirtualPackagePath(xuid, data)) {
    if (auto stat = title_.file_system.Stat(*virtual_path);
        stat && filesystem::HasFlags(stat->attributes, filesystem::FileAttributes::kDirectory)) {
      return true;
    }
  }
  return false;
}

Result<void> ContentManager::WriteContentHeaderFile(u64 xuid, kernel::XCONTENT_AGGREGATE_DATA data,
                                                    u32 license_mask) {
  if (data.title_id == static_cast<u32>(-1)) {
    data.title_id = this->GetTitleID();
  }
  if (data.xuid == static_cast<u64>(-1)) {
    data.xuid = xuid;
  }
  auto header_path = ResolveHeaderPathFor(xuid, data);
  auto parent_path = header_path.parent_path();

  if (!std::filesystem::exists(parent_path)) {
    if (!std::filesystem::create_directories(parent_path)) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }
  }

  std::vector<u8> header(sizeof(kernel::XCONTENT_AGGREGATE_DATA) +
                         (license_mask != 0 ? sizeof(license_mask) : 0));
  std::memcpy(header.data(), &data, sizeof(kernel::XCONTENT_AGGREGATE_DATA));
  if (license_mask != 0) {
    std::memcpy(header.data() + sizeof(kernel::XCONTENT_AGGREGATE_DATA), &license_mask,
                sizeof(license_mask));
  }
  if (!platform::WriteHostFile(header_path, header)) {
    return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  return Ok();
}

Result<kernel::XCONTENT_AGGREGATE_DATA> ContentManager::ReadContentHeaderFile(
    const std::string_view file_name, u64 xuid, u32 title_id,
    rex::kernel::XContentType content_type) const {
  auto header_file_path = ResolvePackageHeaderPath(file_name, xuid, title_id, content_type);
  constexpr u32 kHeaderSize = sizeof(kernel::XCONTENT_AGGREGATE_DATA);

  if (std::filesystem::exists(header_file_path)) {
    std::ifstream file(header_file_path, std::ios::binary);
    if (!file) {
      return Err<kernel::XCONTENT_AGGREGATE_DATA>(
          kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }

    std::array<u8, kHeaderSize> buffer;
    if (!file.read(reinterpret_cast<char*>(buffer.data()), kHeaderSize)) {
      return Err<kernel::XCONTENT_AGGREGATE_DATA>(
          kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }

    kernel::XCONTENT_AGGREGATE_DATA data;
    std::memcpy(&data, buffer.data(), buffer.size());
    return data;
  }

  if (const auto virtual_header = ResolveVirtualHeaderPath(file_name, xuid, title_id, content_type)) {
    if (auto opened = title_.file_system.Open(*virtual_header, {}); opened && opened->file) {
      std::array<u8, kHeaderSize> buffer{};
      if (auto read = opened->file->Read(buffer, 0); read && *read == kHeaderSize) {
        kernel::XCONTENT_AGGREGATE_DATA data;
        std::memcpy(&data, buffer.data(), buffer.size());
        return data;
      }
    }
  }

  return Err<kernel::XCONTENT_AGGREGATE_DATA>(
      kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
}

Result<void> ContentManager::CreateContent(const std::string_view root_name, u64 xuid,
                                           const kernel::XCONTENT_AGGREGATE_DATA& data) {
  {
    std::lock_guard lock(mutex_);
    if (open_packages_.count(string::StringKeyIgnoreCase(root_name))) {
      return Err(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
  }

  auto package_path = ResolvePackagePath(xuid, data);
  if (std::filesystem::exists(package_path)) {
    return Err(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
  }
  if (!std::filesystem::create_directories(package_path)) {
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }
  auto package = ResolvePackage(root_name, xuid, data);
  REX_ASSERT(package != nullptr);

  {
    std::lock_guard lock(mutex_);
    if (open_packages_.count(string::StringKeyIgnoreCase(root_name))) {
      return Err(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
    open_packages_.emplace(string::StringKeyIgnoreCase::Create(root_name), std::move(package));
  }
  return Ok();
}

Result<u32> ContentManager::OpenContent(const std::string_view root_name, u64 xuid,
                                        const kernel::XCONTENT_AGGREGATE_DATA& data) {
  {
    std::lock_guard lock(mutex_);
    if (open_packages_.count(string::StringKeyIgnoreCase(root_name))) {
      return Err<u32>(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
  }

  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);
  if (!IsContentEnabled(title_id, data.content_type, data.GetFileName())) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  auto package = ResolvePackage(root_name, xuid, data);
  if (!package) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  const auto host_header = ResolveHeaderPathFor(xuid, data);
  if (std::filesystem::exists(host_header)) {
    package->LoadPackageLicenseMask(host_header);
  } else {
    const u64 used_xuid =
        (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
    if (const auto virtual_header =
            ResolveVirtualHeaderPath(data.GetFileName(), used_xuid, data.title_id, data.content_type)) {
      package->LoadPackageLicenseMaskFromFileSystem(*virtual_header);
    }
  }
  const u32 license = package->GetPackageLicense();

  {
    std::lock_guard lock(mutex_);
    if (open_packages_.count(string::StringKeyIgnoreCase(root_name))) {
      return Err<u32>(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
    open_packages_.emplace(string::StringKeyIgnoreCase::Create(root_name), std::move(package));
  }
  return license;
}

std::vector<OpenPackageRecord> ContentManager::SaveOpenPackages() const {
  std::lock_guard lock(mutex_);
  std::vector<OpenPackageRecord> records;
  for (const auto& [name, package] : open_packages_) {
    records.push_back({package->GetRootName(), package->GetDeviceIndex(),
                       rex::string::PathToUTF8(package->GetPackagePath()),
                       package->GetPackageContentData(), package->GetPackageLicense()});
  }
  return records;
}

void ContentManager::RestoreOpenPackages(const std::vector<OpenPackageRecord>& packages) {
  // Tear down the old namespace first. Reusing a device for a different package
  // could otherwise collide with whichever root owned it in the abandoned title.
  decltype(open_packages_) stale;
  {
    std::lock_guard lock(mutex_);
    stale.swap(open_packages_);
  }
  stale.clear();
  for (const OpenPackageRecord& record : packages) {
    // Later packages must not reuse a restored device number.
    int count = device_count_.load();
    while (count < static_cast<int>(record.device_index) &&
           !device_count_.compare_exchange_weak(count, static_cast<int>(record.device_index))) {
    }
    // Mounting takes the file system's lock, so the package is made outside ours (as OpenContent does).
    auto package = std::make_unique<ContentPackage>(title_.file_system, record.device_index,
                                                    record.root_name, record.data,
                                                    std::filesystem::path(record.package_path));
    package->SetPackageLicense(record.license);
    std::lock_guard lock(mutex_);
    open_packages_.emplace(string::StringKeyIgnoreCase::Create(record.root_name), std::move(package));
  }
}

void ContentManager::WaitUnlocked() const {
  std::lock_guard lock(mutex_);
}

Result<void> ContentManager::CloseContent(const std::string_view root_name) {
  std::string open_root_name;
  {
    std::lock_guard lock(mutex_);
    auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
    if (it == open_packages_.end()) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
    open_root_name = it->first.GetView();
  }
  CloseOpenedFilesFromContent(open_root_name);
  DetachPackage(open_root_name);
  return Ok();
}

Result<std::vector<u8>> ContentManager::GetContentThumbnail(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  auto thumb_path = package_path / detail::kThumbnailFileName;
  std::lock_guard lock(mutex_);
  if (std::filesystem::exists(thumb_path)) {
    return platform::ReadHostFile(thumb_path);
  }
  if (const auto virtual_path = ResolveVirtualPackagePath(xuid, data)) {
    const std::string virtual_thumb =
        std::format("{}\\{}", *virtual_path, detail::kThumbnailFileName);
    if (auto opened = title_.file_system.Open(virtual_thumb, {}); opened && opened->file) {
      const auto info = opened->file->GetInfo();
      std::vector<u8> buffer(static_cast<size_t>(info.size));
      if (auto read = opened->file->Read(buffer, 0); read && *read == buffer.size()) {
        return buffer;
      }
    }
  }
  return Err<std::vector<u8>>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
}

Result<void> ContentManager::SetContentThumbnail(u64 xuid,
                                                 const kernel::XCONTENT_AGGREGATE_DATA& data,
                                                 std::vector<u8> buffer) {
  auto package_path = ResolvePackagePath(xuid, data);
  std::lock_guard lock(mutex_);
  std::filesystem::create_directories(package_path);
  if (std::filesystem::exists(package_path)) {
    auto thumb_path = package_path / detail::kThumbnailFileName;
    if (!platform::WriteHostFile(thumb_path, buffer)) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }
    return Ok();
  } else {
    return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
}

Result<void> ContentManager::DeleteContent(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.GetFileName(), used_xuid, data.title_id, data.content_type);
  const std::filesystem::path manifest_path = ResolveManifestPath(used_xuid, data);
  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);

  {
    std::lock_guard lock(mutex_);

    if (IsContentOpen(data)) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }

    std::error_code ec;
    auto dir_removed = std::filesystem::remove_all(package_path, ec);
    if (ec ||
        std::filesystem::status(package_path, ec).type() != std::filesystem::file_type::not_found) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }

    std::error_code ec2;
    bool header_removed = std::filesystem::remove(header_path, ec2);
    std::filesystem::remove(manifest_path, ec2);

    std::vector<EnableEntry>& entries = LoadEnableEntriesLocked();
    const std::string file_name = data.GetFileName();
    if (std::erase_if(entries, [&](const EnableEntry& entry) {
          return entry.title_id == title_id && entry.content_type == data.content_type &&
                 entry.file_name == file_name;
        }) != 0) {
      SaveEnableEntriesLocked();
    }

    if (dir_removed == 0 && !header_removed) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
  }
  NotifyContentChanged();
  return Ok();
}

std::filesystem::path ContentManager::ResolveGameUserContentPath() {
  return ResolveGameUserContentPath(user_profile_.GetName());
}

std::filesystem::path ContentManager::ResolveGameUserContentPath(std::string_view user_name) {
  auto title_id = std::format("{:08X}", this->GetTitleID());
  const auto profile_root = root_path_ / title_id / kGameUserContentDirName;
  const auto named_path = profile_root / rex::string::to_path(user_name);
  if (std::filesystem::exists(named_path) || user_name != user_profile_.GetName()) {
    return named_path;
  }

  // Older forks stored title profile blobs by XUID. Keep the current human-readable profile name
  // as the primary layout, but reuse an existing XUID directory when that named profile is absent.
  const auto xuid_path = profile_root / std::format("{:016X}", user_profile_.GetXUID());
  return std::filesystem::exists(xuid_path) ? xuid_path : named_path;
}

std::unique_ptr<ContentPackage> ContentManager::DetachPackage(const std::string_view root_name) {
  std::lock_guard lock(mutex_);
  auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
  if (it == open_packages_.end()) {
    return nullptr;
  }
  std::unique_ptr<ContentPackage> package = std::move(it->second);
  open_packages_.erase(it);
  return package;
}

bool ContentManager::IsContentOpen(const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  return std::any_of(open_packages_.cbegin(), open_packages_.cend(), [&data](const auto& content) {
    return data == content.second->GetPackageContentData();
  });
}

void ContentManager::CloseOpenedFilesFromContent(const std::string_view root_name) {
  const std::optional<std::string> resolved_path =
      title_.file_system.FindLink(std::string(root_name) + ':');
  if (!resolved_path || resolved_path->empty()) {
    return;
  }

  const auto is_separator = [](char c) { return c == '\\' || c == '/'; };
  const std::string_view root = *resolved_path;
  const std::vector<kernel::Pinned<kernel::IOpenedFile>> all_files_handles =
      title_.objects.All<kernel::IOpenedFile>();
  for (const kernel::Pinned<kernel::IOpenedFile>& file : all_files_handles) {
    const std::string file_path = file->GetAbsolutePath();
    if (!rex::string::utf8_starts_with_case(file_path, root)) {
      continue;
    }
    const std::string_view rest = std::string_view(file_path).substr(root.size());
    if (rest.empty() || is_separator(rest.front()) || is_separator(root.back())) {
      if (file.GetHandle()) {
        kernel::CloseOwned(title_.objects, file.GetHandle());
      }
    }
  }
}

Result<u32> ContentManager::GetContentDeviceID(const std::string_view root_name) const {
  std::lock_guard lock(mutex_);
  auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
  if (it == open_packages_.end()) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  return it->second->GetPackageContentData().device_id;
}

u32 ContentManager::GetTitleID() const {
  auto module =
      title_.objects.Get<kernel::ILoadedModule>(title_.modules.GetExecutable().value_or(0));
  if (!module) {
    return 0;
  }

  kernel::XEXOptExecutionInfo* exec_info = 0;
  module->OptHeader(kernel::kXEXHeaderExecutionInfo, &exec_info);

  if (exec_info) {
    return exec_info->title_id;
  }

  return 0;
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> ContentManager::GetTitleXDBF() const {
  auto module =
      title_.objects.Get<kernel::ILoadedModule>(title_.modules.GetExecutable().value_or(0));
  if (!module) {
    return title_.file_system_factory.OpenXDBF(nullptr, 0);
  }
  return GetModuleXDBF(*module);
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> ContentManager::GetModuleXDBF(
    const kernel::ILoadedModule& exec_module) const {
  u32 resource_data = 0;
  u32 resource_size = 0;
  if (kernel::XSUCCEEDED(exec_module.GetSection(std::format("{:08X}", exec_module.GetTitleID()),
                                                &resource_data, &resource_size))) {
    return title_.file_system_factory.OpenXDBF(title_.membase.TranslateVirtual(resource_data),
                                               resource_size);
  }
  return title_.file_system_factory.OpenXDBF(nullptr, resource_size);
}

}  // namespace rex::xam
