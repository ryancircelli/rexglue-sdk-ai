/**
 * @file        kernel/mods.cpp
 * @brief       Mod folders (see rex/kernel/mods.h).
 */
#include <rex/kernel/mods.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <tuple>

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

struct Loaded {
  fs::file_time_type mtime;
  uintmax_t size;
  uint32_t address;
};
std::mutex g_mutex;
std::map<std::string, Loaded> g_loaded;  // key: mod + '/' + relative (lower case)
}  // namespace

fs::path Root() { return rex::SharedFolder(fs::absolute(REX_PATHS().user_root.Get())) / "mods"; }
fs::path BundledRoot() { return rex::platform::GetExecutableFolder() / ".." / "Resources" / "mods"; }

uint32_t LoadFile(std::string_view relative, uint8_t* base, uint32_t* size_out) {
  const std::string mod = kernel::GetRuntimeSettings().mod.Get();
  if (mod.empty() || mod.find_first_of("/\\") != std::string::npos || mod == "..") return 0;
  fs::path file = FindNoCase(Root() / mod, relative);
  if (file.empty()) file = FindNoCase(BundledRoot() / mod, relative);
  std::error_code ec;
  if (file.empty() || !fs::is_regular_file(file, ec)) return 0;
  const auto mtime = fs::last_write_time(file, ec);
  const auto size = fs::file_size(file, ec);
  if (ec || size == 0 || size > 64u << 20) return 0;

  std::lock_guard lock(g_mutex);
  const std::string key = Lower(mod + "/" + std::string(relative));
  if (size_out) *size_out = static_cast<uint32_t>(size);
  if (auto it = g_loaded.find(key); it != g_loaded.end() && it->second.mtime == mtime && it->second.size == size)
    return it->second.address;
  auto* runtime = kernel::TitleState::GetActive();
  if (!runtime) return 0;
  // Never freed: the game may still point at an older copy, and mods are small.
  const uint32_t address = runtime->GetGuestHeap().SystemHeapAlloc(static_cast<uint32_t>(size) + 1, 0x10);
  if (!address) {
    REXLOG_WARN("[mods] {}: no guest memory for {} ({} bytes)", mod, relative, size);
    return 0;
  }
  std::ifstream in(file, std::ios::binary);
  in.read(reinterpret_cast<char*>(base + address), static_cast<std::streamsize>(size));
  if (!in) {
    REXLOG_WARN("[mods] {}: could not read {}", mod, file.string());
    return 0;
  }
  base[address + size] = 0;
  g_loaded[key] = {mtime, size, address};
  REXLOG_INFO("[mods] {}: {} ({} bytes) at {:08X}", mod, relative, size, address);
  return address;
}

}  // namespace rex::mods
