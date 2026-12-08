// SPDX-License-Identifier: 0BSD

#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <utility>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace rex::gpu::v10::metal {
// One scalar per line (or per ';'): ps|vs HEX_HASH REGISTER COMPONENT FLOAT.
// Parse transactionally: a bad edit leaves the previous set working.
struct MetalConstantOverride {
  bool pixel;
  uint64_t hash;
  unsigned reg, component;
  float value;
};
inline bool ParseMetalConstantOverrides(
    const std::string& text, std::vector<MetalConstantOverride>& output) {
  std::vector<MetalConstantOverride> candidate;
  std::string normalized = text;
  std::replace(normalized.begin(), normalized.end(), ';', '\n');
  std::istringstream lines(normalized);
  std::string line;
  while (std::getline(lines, line)) {
    line = line.substr(0, line.find('#'));
    std::istringstream fields(line);
    std::string stage, hash, extra;
    MetalConstantOverride item{};
    if (!(fields >> stage)) continue;
    if (!(fields >> hash >> item.reg >> item.component >> item.value) ||
        (fields >> extra) || (stage != "ps" && stage != "vs") ||
        item.reg > 255 || item.component > 3 || !std::isfinite(item.value)) return false;
    // from_chars, not stoull: no exceptions (builds that link the host allocator abort on throw).
    const auto [end, ec] = std::from_chars(hash.data(), hash.data() + hash.size(), item.hash, 16);
    if (ec != std::errc() || end != hash.data() + hash.size()) return false;
    item.pixel = stage == "ps";
    candidate.push_back(item);
    if (candidate.size() > 4096) return false;
  }
  output = std::move(candidate);
  return true;
}
inline void ApplyMetalConstantOverrides(
    const std::vector<MetalConstantOverride>& overrides, bool pixel,
    uint64_t hash, const uint64_t* bitmap, uint8_t* data, size_t size) {
  for (const auto& item : overrides) {
    if (item.pixel != pixel || item.hash != hash ||
        !(bitmap[item.reg / 64] & (uint64_t(1) << (item.reg % 64)))) continue;
    size_t packed = 0;
    for (unsigned r = 0; r < item.reg; ++r)
      packed += (bitmap[r / 64] >> (r % 64)) & 1;
    size_t offset = (packed * 4 + item.component) * sizeof(float);
    if (offset + sizeof(float) <= size) std::memcpy(data + offset, &item.value, sizeof(float));
  }
}
}  // namespace rex::gpu::v10::metal
