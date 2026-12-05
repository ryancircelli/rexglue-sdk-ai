// SPDX-License-Identifier: 0BSD
// Sharing the machine's pads between copies of one game (REX_INSTANCE): every copy sees every pad,
// and a claim file shared by the copies says which copy uses which pad.

#include <algorithm>
#include <cstdio>
#include <format>
#include <fstream>
#include <sstream>
#include <system_error>

#include <rex/platform.h>
#if !REX_PLATFORM_WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "hid/input_internal.h"

namespace rex::hid::detail {

namespace {

// The model part of a path key ("p:VVVV:PPPP:..."), empty for other keys.
std::string_view PathModel(std::string_view key) {
  return key.starts_with("p:") && key.size() > 11 ? key.substr(2, 9) : std::string_view{};
}

}  // namespace

std::string PadClaimKey(const rex::hid::PadIdentity& pad) {
  if (!pad.serial.empty())
    return std::format("s:{:04x}:{:04x}:{}", pad.vendor, pad.product, pad.serial);
  if (pad.xinput_slot >= 0)
    return std::format("x:{}", pad.xinput_slot);
  if (!pad.path.empty())
    return std::format("p:{:04x}:{:04x}:{}", pad.vendor, pad.product, pad.path);
  return {};
}

std::vector<bool> ClaimPads(std::vector<PadClaim>& claims, const std::vector<std::string>& present,
                            u32 me, u32 copies, u32 limit) {
  auto is_present = [&](const std::string& key) { return std::ranges::find(present, key) != present.end(); };
  auto find = [&](const std::string& key) {
    return std::ranges::find_if(claims, [&](const PadClaim& c) { return c.key == key; });
  };
  auto held = [&](u32 copy) {
    return std::ranges::count_if(claims, [&](const PadClaim& c) { return c.owner == copy && is_present(c.key); });
  };
  for (const std::string& key : present) {
    if (key.empty() || find(key) != claims.end())
      continue;
    // A serial-less pad back under a new path (a receiver pad that re-paired, a pad on another port) goes to the
    // copy that lost one of that model, so a reconnect never moves a player to another copy.
    const auto model = PathModel(key);
    auto away = model.empty() ? claims.end() : std::ranges::find_if(claims, [&](const PadClaim& c) {
      return PathModel(c.key) == model && !is_present(c.key) && c.owner < copies && u32(held(c.owner)) < limit;
    });
    if (away != claims.end()) {
      away->key = key;
      continue;
    }
    u32 best = copies;
    for (u32 copy = 0; copy < copies; ++copy)
      if (u32(held(copy)) < limit && (best == copies || held(copy) < held(best)))
        best = copy;
    if (best < copies)
      claims.push_back({key, best});
  }
  // A copy uses its oldest `limit` present claims: one that comes back while a newer pad stands in takes over.
  std::vector<bool> mine;
  for (const std::string& key : present) {
    const auto claim = key.empty() ? claims.end() : find(key);
    const bool own = claim != claims.end() && claim->owner == me;
    mine.push_back(own && u32(std::count_if(claims.begin(), claim, [&](const PadClaim& c) {
                     return c.owner == me && is_present(c.key);
                   })) < limit);
  }
  return mine;
}

std::vector<PadClaim> ParseClaims(std::string_view text) {
  std::vector<PadClaim> claims;
  std::istringstream in{std::string(text)};
  std::string line;
  while (std::getline(in, line)) {
    const auto tab = line.find('\t');
    unsigned owner = 0;
    if (tab == std::string::npos || tab + 1 >= line.size() || std::sscanf(line.c_str(), "%u", &owner) != 1)
      continue;
    claims.push_back({line.substr(tab + 1), owner});
  }
  return claims;
}

std::string FormatClaims(const std::vector<PadClaim>& claims) {
  std::string text;
  for (const PadClaim& claim : claims)
    if (claim.key.find('\n') == std::string::npos)
      text += std::format("{}\t{}\n", claim.owner, claim.key);
  return text;
}

bool ClaimPadsInFile(const std::filesystem::path& file, const std::vector<std::string>& present, u32 me,
                     u32 copies, u32 limit, std::vector<bool>& mine) {
#if REX_PLATFORM_WIN32
  // shortcut: no shared claim file on Windows (the caller keeps claims in memory), add LockFileEx when copies run there.
  (void)file, (void)present, (void)me, (void)copies, (void)limit, (void)mine;
  return false;
#else
  const int fd = ::open(file.c_str(), O_RDWR | O_CREAT, 0600);
  if (fd < 0)
    return false;
  bool ok = ::flock(fd, LOCK_EX) == 0;
  if (ok) {
    std::string text;
    char buffer[4096];
    for (ssize_t n; (n = ::pread(fd, buffer, sizeof(buffer), off_t(text.size()))) > 0;)
      text.append(buffer, size_t(n));
    auto claims = ParseClaims(text);
    mine = ClaimPads(claims, present, me, copies, limit);
    const std::string out = FormatClaims(claims);
    ok = out == text || (::ftruncate(fd, 0) == 0 && ::pwrite(fd, out.data(), out.size(), 0) == ssize_t(out.size()));
  }
  ::close(fd);  // releases the lock
  return ok;
#endif
}

}  // namespace rex::hid::detail
