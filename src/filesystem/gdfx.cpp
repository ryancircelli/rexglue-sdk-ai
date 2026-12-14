/**
 * @file        filesystem/gdfx.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/vfs/devices/disc_image_device.cc (Ben Vanik, 2020).
 */

#include "container_parse.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/filesystem/file_stat.h>
#include <rex/types.h>
#include <rex/math.h>

#include "filesystem/host_file.h"

namespace rex::filesystem::detail {

namespace {

constexpr u64 kSectorSize = 2_KiB;
constexpr u64 kMagicSector = 32;
constexpr u64 kMinRootSize = 13;
constexpr u64 kMaxRootSize = 32_MiB;
constexpr u64 kEntryHeaderSize = 14;
constexpr std::array<u64, 5> kGameOffsets = {0x00000000, 0x0000FB20, 0x00020600, 0x02080000,
                                             0x0FD90000};
constexpr std::string_view kMagic = "MICROSOFT*XBOX*MEDIA";

constexpr u64 kUnixEpochTicks = 10000 * 11644473600000LL;

class GDFXImage {
 public:
  explicit GDFXImage(std::span<const u8> bytes) : span_(bytes), size_(bytes.size()) {}
  GDFXImage(HostFile& file, u64 size) : file_(&file), size_(size) {}

  [[nodiscard]] bool IsInBounds(u64 offset, u64 length) const {
    return offset <= size_ && size_ - offset >= length;
  }

  [[nodiscard]] Result<void> ReadBytes(u64 offset, std::span<u8> out) {
    if (!IsInBounds(offset, out.size())) {
      return Err(Corrupt("GDFX read is outside the image"));
    }
    if (out.empty()) {
      return Ok();
    }
    if (!file_) {
      std::memcpy(out.data(), span_.data() + offset, out.size());
      return Ok();
    }
    constexpr u64 kCacheWindow = 64_KiB;
    if (out.size() <= kCacheWindow / 2) {
      if (offset < cache_offset_ || offset + out.size() > cache_offset_ + cache_valid_) {
        const u64 aligned_offset = offset & ~u64{0xFFF};
        const u64 to_read = std::min(kCacheWindow, size_ - aligned_offset);
        cache_.resize(static_cast<size_t>(to_read));
        size_t got = 0;
        while (got < cache_.size()) {
          REX_TRY(size_t n,
                  file_->Read(aligned_offset + got, std::span<u8>(cache_).subspan(got)));
          if (n == 0) {
            return Err(Corrupt("GDFX read hit unexpected EOF"));
          }
          got += n;
        }
        cache_offset_ = aligned_offset;
        cache_valid_ = got;
      }
      std::memcpy(out.data(), cache_.data() + static_cast<size_t>(offset - cache_offset_),
                  out.size());
      return Ok();
    }
    size_t got = 0;
    while (got < out.size()) {
      REX_TRY(size_t n, file_->Read(offset + got, out.subspan(got)));
      if (n == 0) {
        return Err(Corrupt("GDFX read hit unexpected EOF"));
      }
      got += n;
    }
    return Ok();
  }

  template <typename T>
  [[nodiscard]] std::optional<T> ReadAt(u64 offset) {
    if (!IsInBounds(offset, sizeof(T))) {
      return std::nullopt;
    }
    std::array<u8, sizeof(T)> buf{};
    if (!ReadBytes(offset, buf)) {
      return std::nullopt;
    }
    T value;
    std::memcpy(&value, buf.data(), sizeof(T));
    return value;
  }

 private:
  std::span<const u8> span_;
  HostFile* file_ = nullptr;
  u64 size_ = 0;
  std::vector<u8> cache_;
  u64 cache_offset_ = 0;
  u64 cache_valid_ = 0;
};

bool MagicAt(std::span<const u8> image, u64 offset) {
  return IsInBounds(image, offset, kMagic.size()) &&
         std::memcmp(image.data() + offset, kMagic.data(), kMagic.size()) == 0;
}

bool MagicAt(HostFile& file, u64 file_size, u64 offset) {
  if (offset > file_size || file_size - offset < kMagic.size()) {
    return false;
  }
  std::array<u8, kMagic.size()> buf{};
  size_t got = 0;
  while (got < buf.size()) {
    auto n = file.Read(offset + got, std::span<u8>(buf).subspan(got));
    if (!n || *n == 0) {
      return false;
    }
    got += *n;
  }
  return std::memcmp(buf.data(), kMagic.data(), kMagic.size()) == 0;
}

std::optional<u64> FindGameOffset(std::span<const u8> image) {
  for (const u64 offset : kGameOffsets) {
    if (MagicAt(image, offset + (kMagicSector * kSectorSize))) {
      return offset;
    }
  }
  return std::nullopt;
}

std::optional<u64> FindGameOffset(HostFile& file, u64 file_size) {
  for (const u64 offset : kGameOffsets) {
    if (MagicAt(file, file_size, offset + (kMagicSector * kSectorSize))) {
      return offset;
    }
  }
  return std::nullopt;
}

struct Visit {
  u64 table = 0;
  u32 ordinal = 0;
  u32 parent = 0;
  bool emit = false;
  u32 sector = 0;
  u32 length = 0;
  u8 attributes = 0;
  // NOLINTNEXTLINE(readability-redundant-member-init) designated initializers omit this field
  std::string name = {};
};

class GDFXReader {
 public:
  GDFXReader(GDFXImage& image, u64 game_offset) : image_(image), game_offset_(game_offset) {}

  [[nodiscard]] Result<void> Walk(u64 root_table, std::vector<ContainerNode>& nodes) {
    std::vector<Visit> stack;
    stack.push_back({.table = root_table});
    while (!stack.empty()) {
      Visit visit = std::move(stack.back());
      stack.pop_back();
      if (visit.emit) {
        Emit(std::move(visit), nodes, stack);
        continue;
      }
      REX_TRY_VOID(Expand(visit, stack));
    }
    return Ok();
  }

 private:
  [[nodiscard]] Result<void> Expand(const Visit& visit, std::vector<Visit>& stack) {
    if (!visited_.insert({visit.table, visit.ordinal}).second) {
      return Err(Corrupt(
          std::format("GDFX entry {} of the table at {:#x} repeats", visit.ordinal, visit.table)));
    }
    const u64 entry_offset = static_cast<u64>(visit.ordinal) * 4;
    if (!image_.IsInBounds(visit.table + entry_offset, kEntryHeaderSize)) {
      return Err(Corrupt(std::format("GDFX entry {} of the table at {:#x} is outside the image",
                                     visit.ordinal, visit.table)));
    }
    std::array<u8, kEntryHeaderSize> header{};
    REX_TRY_VOID(image_.ReadBytes(visit.table + entry_offset, header));
    u16 node_l = 0;
    u16 node_r = 0;
    Visit entry{
        .table = visit.table, .ordinal = visit.ordinal, .parent = visit.parent, .emit = true};
    std::memcpy(&node_l, header.data() + 0, sizeof(node_l));
    std::memcpy(&node_r, header.data() + 2, sizeof(node_r));
    std::memcpy(&entry.sector, header.data() + 4, sizeof(entry.sector));
    std::memcpy(&entry.length, header.data() + 8, sizeof(entry.length));
    entry.attributes = header[12];
    const u8 name_length = header[13];
    if (!image_.IsInBounds(visit.table + entry_offset + kEntryHeaderSize, name_length)) {
      return Err(Corrupt(std::format("GDFX name of entry {} is outside the image", visit.ordinal)));
    }
    entry.name.resize(name_length);
    if (name_length > 0) {
      REX_TRY_VOID(image_.ReadBytes(
          visit.table + entry_offset + kEntryHeaderSize,
          std::span<u8>(reinterpret_cast<u8*>(entry.name.data()), name_length)));
    }
    if (node_r) {
      stack.push_back({.table = visit.table, .ordinal = node_r, .parent = visit.parent});
    }
    stack.push_back(std::move(entry));
    if (node_l) {
      stack.push_back({.table = visit.table, .ordinal = node_l, .parent = visit.parent});
    }
    return Ok();
  }

  void Emit(Visit visit, std::vector<ContainerNode>& nodes, std::vector<Visit>& stack) const {
    ContainerNode node;
    node.info.name = std::move(visit.name);
    node.parent = visit.parent;
    node.info.attributes =
        static_cast<FileAttributes>(visit.attributes) | FileAttributes::kReadOnly;
    node.info.size = visit.length;
    node.info.allocation_size =
        RoundUpNonZero(static_cast<u64>(visit.length), u64{kBytesPerSector});
    node.info.create_time = kUnixEpochTicks;
    node.info.access_time = kUnixEpochTicks;
    node.info.write_time = kUnixEpochTicks;
    const u64 data_offset = game_offset_ + (static_cast<u64>(visit.sector) * kSectorSize);
    const bool directory = HasFlags(node.info.attributes, FileAttributes::kDirectory);
    if (!directory) {
      node.extents.push_back({.file = 0, .offset = data_offset, .length = visit.length});
    }
    const auto index = static_cast<u32>(nodes.size());
    nodes.push_back(std::move(node));
    nodes[visit.parent].children.push_back(index);
    if (directory && visit.length) {
      stack.push_back({.table = data_offset, .parent = index});
    }
  }

  GDFXImage& image_;
  u64 game_offset_ = 0;
  std::set<std::pair<u64, u32>> visited_;
};

[[nodiscard]] Result<void> ParseGDFXImage(GDFXImage& image, u64 game_offset,
                                          std::vector<ContainerNode>& nodes) {
  const u64 volume = game_offset + (kMagicSector * kSectorSize);
  auto root_sector = image.ReadAt<u32>(volume + 20);
  auto root_size = image.ReadAt<u32>(volume + 24);
  if (!root_sector || !root_size) {
    return Err(Corrupt("GDFX volume descriptor is outside the image"));
  }
  if (*root_size < kMinRootSize || *root_size > kMaxRootSize) {
    return Err(Corrupt(std::format("GDFX root table size {} is out of range", *root_size)));
  }
  const u64 root_offset = game_offset + (static_cast<u64>(*root_sector) * kSectorSize);
  if (!image.IsInBounds(root_offset, *root_size)) {
    return Err(Corrupt("GDFX root table is outside the image"));
  }
  nodes.front().info.attributes = FileAttributes::kDirectory;
  GDFXReader reader(image, game_offset);
  return reader.Walk(root_offset, nodes);
}

}  // namespace

bool IsGDFX(std::span<const u8> image) {
  return FindGameOffset(image).has_value();
}

bool IsGDFX(HostFile& file, u64 file_size) {
  return FindGameOffset(file, file_size).has_value();
}

[[nodiscard]] Result<void> ParseGDFX(std::span<const u8> image, std::vector<ContainerNode>& nodes) {
  auto game_offset = FindGameOffset(image);
  if (!game_offset) {
    return Err(Corrupt("GDFX magic not found"));
  }
  GDFXImage source(image);
  return ParseGDFXImage(source, *game_offset, nodes);
}

[[nodiscard]] Result<void> ParseGDFX(HostFile& file, u64 file_size,
                                     std::vector<ContainerNode>& nodes) {
  auto game_offset = FindGameOffset(file, file_size);
  if (!game_offset) {
    return Err(Corrupt("GDFX magic not found"));
  }
  GDFXImage source(file, file_size);
  return ParseGDFXImage(source, *game_offset, nodes);
}

}  // namespace rex::filesystem::detail
