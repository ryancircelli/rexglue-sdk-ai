// SPDX-License-Identifier: 0BSD
// Multi-instance environment: REX_INSTANCE (0..15) and REX_INSTANCE_COUNT name this process's slot when several
// copies of one game run on one machine. BO2_INSTANCE / BO2_INSTANCE_COUNT are the old names and stay accepted;
// the REX_ name wins when both are set.
//
// With REX_INSTANCE = i the app keeps copy i's profile, saves, settings and caches under <user root>/instances/<i>
// and moves its System Link ports (xam/system_link.h); the copies share the machine's pads (hid.instance_pads).
// With REX_INSTANCE_COUNT = n (2..8) as well, the copies share the main display as a grid: copy i opens borderless
// in tile i, never full screen.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

namespace rex {

inline std::filesystem::path NormalizeFolderPath(std::filesystem::path path) {
  path = path.lexically_normal();
  while (!path.empty() && path.filename().empty()) {
    const std::filesystem::path parent = path.parent_path();
    if (parent == path) break;
    path = parent;
  }
  return path;
}

inline const char* InstanceEnv() {
  if (const char* value = std::getenv("REX_INSTANCE")) return value;
  return std::getenv("BO2_INSTANCE");
}

inline const char* InstanceCountEnv() {
  if (const char* value = std::getenv("REX_INSTANCE_COUNT")) return value;
  return std::getenv("BO2_INSTANCE_COUNT");
}

inline constexpr int kMaxInstanceIndex = 15;
inline constexpr int kMaxInstanceCount = 8;  // copies one grid (and the launchers) offer

// A whole decimal number in [low, high], else -1.
inline int ParseInstanceNumber(const char* text, int low, int high) {
  if (!text || !*text) return -1;
  char* end = nullptr;
  const long value = std::strtol(text, &end, 10);
  return *end || value < low || value > high ? -1 : int(value);
}

// This copy's number (REX_INSTANCE, 0..15), or -1 when unset or malformed.
inline int InstanceIndex() {
  return ParseInstanceNumber(InstanceEnv(), 0, kMaxInstanceIndex);
}

// Copies sharing the display grid (REX_INSTANCE_COUNT, 2..8), or -1 when unset or malformed.
inline int InstanceCount() {
  return ParseInstanceNumber(InstanceCountEnv(), 2, kMaxInstanceCount);
}

struct InstanceRect {
  int x = 0, y = 0, w = 0, h = 0;
};

// Tile `index` of a near-square grid of `count` tiles over `area`, row by row (2: side by side; 3-4: 2x2; 5-6: 3x2;
// 7-8: 3x3). Neighbouring tiles share their edges exactly.
constexpr InstanceRect InstanceTile(InstanceRect area, int index, int count) {
  int columns = 1;
  while (columns * columns < count) ++columns;
  const int rows = (count + columns - 1) / columns;
  const int column = index % columns, row = index / columns;
  const int left = area.x + column * area.w / columns, right = area.x + (column + 1) * area.w / columns;
  const int top = area.y + row * area.h / rows, bottom = area.y + (row + 1) * area.h / rows;
  return {left, top, right - left, bottom - top};
}

// Copy `index`'s own folder below a root; a root that already is it stays as it is (a title hook did it first).
inline std::filesystem::path InstanceFolder(const std::filesystem::path& root, int index) {
  const std::filesystem::path normalized = NormalizeFolderPath(root);
  const std::string own = std::to_string(index);
  if (normalized.filename() == own && normalized.parent_path().filename() == "instances") return normalized;
  return normalized / "instances" / own;
}

// The folder every copy shares: <root> for <root>/instances/<n>, else the folder itself.
inline std::filesystem::path SharedFolder(const std::filesystem::path& folder) {
  const std::filesystem::path normalized = NormalizeFolderPath(folder);
  const std::string name = normalized.filename().string();
  const bool numbered = !name.empty() && name.find_first_not_of("0123456789") == std::string::npos;
  return numbered && normalized.parent_path().filename() == "instances"
             ? normalized.parent_path().parent_path()
             : normalized;
}

}  // namespace rex
