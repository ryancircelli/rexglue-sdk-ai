/**
 * @file        kernel/mods.cpp
 * @brief       Mod folders (see rex/kernel/mods.h).
 */
#include <rex/kernel/mods.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <rex/instance_env.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/platform/file.h>

#include "kernel/settings_access.h"
#include "kernel/title_state.h"

namespace rex::mods {
namespace fs = std::filesystem;

namespace {
std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

// `relative` under `dir`, each part matched without case (mods come from Windows-made folders).
fs::path FindNoCase(fs::path dir, std::string_view relative) {
  std::string rel(relative);
  std::replace(rel.begin(), rel.end(), '\\', '/');
  size_t start = 0;
  while (start <= rel.size()) {
    const size_t end = std::min(rel.find('/', start), rel.size());
    const std::string part = rel.substr(start, end - start);
    start = end + 1;
    if (part.empty() || part == ".") continue;
    if (part == "..") return {};  // stays inside the mod folder
    std::error_code ec;
    fs::path hit;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
      if (Lower(e.path().filename().string()) == Lower(part)) {
        hit = e.path();
        break;
      }
    }
    if (hit.empty()) return {};
    dir = hit;
  }
  return dir;
}

constexpr uint32_t kReplacementTag = 0x53444F4D;  // "MODS"

struct alignas(16) Replacement {
  uint32_t tag;
  uint32_t asset;
  uint32_t size;
};
}  // namespace

fs::path Root() { return rex::SharedFolder(fs::absolute(REX_PATHS().user_root.Get())) / "mods"; }
fs::path BundledRoot() { return rex::platform::GetExecutableFolder() / ".." / "Resources" / "mods"; }

uint32_t LoadFile(std::string_view relative, uint8_t* base, uint32_t asset, uint32_t* size_out) {
  if (size_out) *size_out = 0;
  const std::string mod = kernel::GetRuntimeSettings().mod.Get();
  if (mod.empty() || mod.find_first_of("/\\") != std::string::npos || mod == "..") return 0;
  fs::path file = FindNoCase(Root() / mod, relative);
  if (file.empty()) file = FindNoCase(BundledRoot() / mod, relative);
  std::error_code ec;
  if (file.empty() || !fs::is_regular_file(file, ec)) return 0;
  const auto size = fs::file_size(file, ec);
  if (ec || size == 0 || size > 64u << 20) return 0;

  auto* runtime = kernel::TitleState::GetActive();
  if (!runtime) return 0;
  std::vector<char> data(static_cast<size_t>(size));
  std::ifstream in(file, std::ios::binary);
  if (!in.read(data.data(), static_cast<std::streamsize>(size))) {
    REXLOG_WARN("[mods] {}: could not read {}", mod, file.string());
    return 0;
  }

  // The game's script VM may still reference an older asset. The title heap owns all copies.
  const uint32_t bytes = static_cast<uint32_t>(size);
  const uint32_t allocation =
      runtime->GetGuestHeap().SystemHeapAlloc(sizeof(Replacement) + bytes + 1, alignof(Replacement));
  if (!allocation) {
    REXLOG_WARN("[mods] {}: no guest memory for {} ({} bytes)", mod, relative, size);
    return 0;
  }
  const Replacement replacement{kReplacementTag, asset, bytes};
  std::memcpy(base + allocation, &replacement, sizeof(replacement));
  const uint32_t address = allocation + sizeof(Replacement);
  std::memcpy(base + address, data.data(), bytes);
  base[address + bytes] = 0;
  if (size_out) *size_out = bytes;
  REXLOG_INFO("[mods] {}: {} ({} bytes) at {:08X}", mod, relative, size, address);
  return address;
}

bool IsLoadedFile(uint32_t address, uint32_t size, uint32_t asset) {
  if (address <= sizeof(Replacement) || !size || address % alignof(Replacement) != 0) return false;
  auto* runtime = kernel::TitleState::GetActive();
  if (!runtime) return false;
  const uint32_t allocation = address - sizeof(Replacement);
  if (!runtime->GetGuestHeap().IsAddressMapped(allocation) ||
      !runtime->GetGuestHeap().IsAddressMapped(address - 1))
    return false;
  const uint8_t* start = runtime->GetMembase().GetBase() + allocation;
  Replacement replacement{};
  std::memcpy(&replacement, start, sizeof(replacement));
  return replacement.tag == kReplacementTag && replacement.asset == asset &&
         replacement.size == size;
}

namespace {
uint32_t LoadBe32(const uint8_t* base, uint32_t addr) {
  uint32_t v = 0;
  std::memcpy(&v, base + addr, 4);
  return __builtin_bswap32(v);
}

void StoreBe32(uint8_t* base, uint32_t addr, uint32_t value) {
  const uint32_t be = __builtin_bswap32(value);
  std::memcpy(base + addr, &be, sizeof(be));
}
}  // namespace

GuestAssetInfo TryReplaceGuestAsset(uint8_t* base, uint32_t header,
                                    const GuestAssetLayout& layout,
                                    const char* legacy_dump_env) {
  if (!base || !header) return {};
  const uint32_t name = LoadBe32(base, header + layout.name_offset);
  const uint32_t size = LoadBe32(base, header + layout.size_offset);
  const uint32_t data = LoadBe32(base, header + layout.data_offset);
  if (!name) return {};
  const auto* relative = reinterpret_cast<const char*>(base + name);
  if (IsLoadedFile(data, size, header)) {
    return {relative, data, size, true};
  }

  const char* dump = std::getenv("REX_MOD_ASSET_DUMP");
  if ((!dump || !*dump) && legacy_dump_env) {
    dump = std::getenv(legacy_dump_env);
  }
  if (dump && *dump && data && size && size <= (16u << 20)) {
    const auto out = fs::path(dump) / relative;
    std::error_code ec;
    if (!fs::exists(out, ec)) {
      fs::create_directories(out.parent_path(), ec);
      std::ofstream(out, std::ios::binary)
          .write(reinterpret_cast<const char*>(base + data), static_cast<std::streamsize>(size));
    }
  }

  uint32_t mod_size = 0;
  if (const uint32_t replacement = LoadFile(relative, base, header, &mod_size)) {
    StoreBe32(base, header + layout.size_offset, mod_size);
    StoreBe32(base, header + layout.data_offset, replacement);
    return {relative, replacement, mod_size, true};
  }
  return {relative, data, size, false};
}

}  // namespace rex::mods
