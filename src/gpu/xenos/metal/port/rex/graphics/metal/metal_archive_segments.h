#pragma once

// Naming and rollover rules of the Metal pipeline binary archive segments
// ("<key>.seg000007.binarchive", ".seg000008.full.binarchive"). Pure helpers,
// unit-tested in tests/unit/gpu/metal_archive_segments_test.cpp.

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace rex::graphics::metal {

// Segments over this size are not saved (and removed at load).
constexpr uint64_t kMaxArchiveSegmentBytes = 64ULL * 1024 * 1024;
// A launch that finds this many segments compacts them: its archive also
// receives every pipeline found in the older segments and its first saved
// chunk is a ".full" segment that supersedes them. Each launch saves its
// warm-up in several chunks (kArchiveSegmentRollAdds), so the budget is larger
// than the old 16.
constexpr size_t kMaxArchiveSegments = 48;

// Save and replace a segment after this many adds: BO2 pipelines serialize to
// about 125 KB each, so a 1,500-pipeline warm-up in one segment (187 MB) was
// over the cap and thrown away every launch.
constexpr uint32_t kArchiveSegmentRollAdds = 300;

// ".../X.seg000007.binarchive" or ".seg000007.full.binarchive" ->
// ".../X.seg000008.binarchive" (never ".full": the chunks after a compacting
// ".full" chunk, or a fresh segment after a failed save, must not supersede
// the segments before them).
inline std::filesystem::path NextArchiveSegmentPath(
    const std::filesystem::path& path) {
  std::string name = path.filename().string();
  const size_t seg = name.rfind(".seg");
  if (seg == std::string::npos) {
    return path.string() + ".next";
  }
  size_t digits = seg + 4;
  size_t end = digits;
  while (end < name.size() &&
         std::isdigit(static_cast<unsigned char>(name[end]))) {
    ++end;
  }
  if (end == digits) {
    return path.string() + ".next";
  }
  const uint32_t index =
      uint32_t(std::stoul(name.substr(digits, end - digits)));
  char next[32];
  std::snprintf(next, sizeof(next), ".seg%06u.binarchive", index + 1);
  return path.parent_path() / (name.substr(0, seg) + next);
}

struct ArchiveSegmentName {
  uint32_t index;
  bool full;
};

// Parses "<prefix><digits>[.full].binarchive" (prefix = "<key>.seg").
inline std::optional<ArchiveSegmentName> ParseArchiveSegmentName(
    const std::string& name, const std::string& prefix) {
  static const std::string suffix = ".binarchive";
  if (name.size() <= prefix.size() + suffix.size() ||
      name.compare(0, prefix.size(), prefix) != 0 ||
      name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
    return std::nullopt;
  }
  std::string middle = name.substr(
      prefix.size(), name.size() - prefix.size() - suffix.size());
  bool full = false;
  if (middle.size() > 5 && middle.compare(middle.size() - 5, 5, ".full") == 0) {
    full = true;
    middle.resize(middle.size() - 5);
  }
  if (middle.empty() || middle.size() > 9 ||
      middle.find_first_not_of("0123456789") != std::string::npos) {
    return std::nullopt;
  }
  return ArchiveSegmentName{uint32_t(std::stoul(middle)), full};
}

// Given segments sorted by index: the first one to keep. The newest ".full"
// segment supersedes every older one (removed at load).
inline size_t FirstKeptArchiveSegment(
    const std::vector<ArchiveSegmentName>& sorted) {
  for (size_t i = sorted.size(); i-- > 0;) {
    if (sorted[i].full) {
      return i;
    }
  }
  return 0;
}

}  // namespace rex::graphics::metal
