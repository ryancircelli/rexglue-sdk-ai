// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/live_control.cpp
 * @brief       Commands for a running test game (see rex/kernel/live_control.h)
 */

#include <rex/kernel/live_control.h>

#include <chrono>
#include <cstdlib>
#include <sstream>
#include <thread>

#include <rex/chrono.h>
#include <rex/kernel/game_patches.h>
#include <rex/kernel/patch.h>
#include <rex/kernel/savepoint.h>
#include <rex/settings_registry.h>

#include "kernel/title_state.h"

namespace rex::kernel {
namespace {

std::string Trim(const std::string& s) {
  const size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  const size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::pair<std::string, std::string> Split(const std::string& s) {
  const std::string t = Trim(s);
  const size_t sp = t.find_first_of(" \t");
  if (sp == std::string::npos) return {t, {}};
  return {t.substr(0, sp), Trim(t.substr(sp))};
}

std::string Setting(const std::string& args) {
  auto [name, value] = Split(args);
  if (name.empty()) return "error usage: cvar NAME [VALUE]";
  auto found = REX_SETTINGS().Find(name);
  if (!found) return "error unknown setting " + name;
  SettingBase* setting = *found;
  if (value.empty()) return "ok " + name + " = " + setting->GetText();
  // A start-up or frozen setting refuses the change with its reason.
  if (auto set = REX_SETTINGS().SetText(name, value); !set) {
    return "error " + set.error().GetDescription();
  }
  return "ok " + name + " = " + setting->GetText() + (setting->IsRestartPending() ? " (takes effect after a restart)" : "");
}

std::string Cmd(const std::string& args) {
  auto [name, rest] = Split(args);
  if (name.empty()) return "error usage: cmd NAME [ARGS]";
  if (auto ran = REX_SETTINGS().Run(name, rest); !ran) return "error " + ran.error().GetDescription();
  return "ok ran " + name;
}

std::string PatchStatus() {
  auto& table = patch::SlotTable::Get();
  return "ok version " + std::to_string(patch::CommittedPatchVersion()) + " slots " + std::to_string(table.size()) +
         " patched " + std::to_string(table.PatchedCount());
}

std::string Patch(const std::string& args) {
  const std::string arg = Trim(args);
  if (arg.empty() || arg == "status") return PatchStatus();
  if (arg == "off") {
    patch::SlotTable::Get().ResetAll();
    return "ok all slots original; " + PatchStatus().substr(3);
  }
  const auto started = std::chrono::steady_clock::now();
  patch::LoadResult r = patch::PreparePatchLibrary(arg);
  if (!r.ok) return "error " + r.error + " (old code kept)";
  // Bound at the next frame boundary (graphics swap); a paused or hung game never commits.
  while (patch::CommittedPatchVersion() < r.version) {
    if (std::chrono::steady_clock::now() - started > std::chrono::seconds(10)) {
      return "error prepared version " + std::to_string(r.version) + " but no frame committed it within 10 s";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  std::ostringstream out;
  out << "ok version " << r.version << " applied " << r.applied << " unmatched " << r.unmatched.size();
  for (size_t i = 0; i < r.unmatched.size() && i < 8; ++i) out << (i ? "," : " (") << r.unmatched[i];
  if (!r.unmatched.empty()) out << (r.unmatched.size() > 8 ? ",...)" : ")");
  out << " bound_ms " << static_cast<int>(ms) << " slots " << patch::SlotTable::Get().size();
  return out.str();
}

std::string Slots(const std::string& args) {
  const auto list = patch::SlotTable::Get().List(Trim(args), 200);
  std::ostringstream out;
  out << "ok " << patch::SlotTable::Get().size() << " slots;";
  for (const auto* s : list) {
    out << ' ' << s->name << (s->current.load(std::memory_order_relaxed) != s->original ? "*" : "");
  }
  return out.str();
}

std::string Timescale(const std::string& args) {
  const std::string arg = Trim(args);
  if (!arg.empty()) {
    char* end = nullptr;
    const double v = std::strtod(arg.c_str(), &end);
    if (!end || *end || v < 0.1 || v > 16.0) return "error usage: timescale X (0.1..16)";
    Clock::SetGuestTimeScalar(static_cast<double>(static_cast<int>(v * 10.0 + 0.5)) / 10.0);
  }
  std::ostringstream out;
  out << "ok timescale " << Clock::GetGuestTimeScalar();
  return out.str();
}

// gamepatch [list] | on N | off N: the patch-file entries the Guide's Patches / Cheats page shows.
std::string GamePatch(const std::string& args) {
  auto [verb, rest] = Split(args);
  const auto list = patches::List();
  if (verb.empty() || verb == "list") {
    std::ostringstream out;
    out << "ok " << list.size() << " patches;";
    for (const auto& e : list)
      out << " [" << e.id << (e.on ? " on" : " off") << (e.available ? "" : " n/a") << "] " << e.title << ";";
    return out.str();
  }
  if (verb != "on" && verb != "off") return "error usage: gamepatch [list] | on N | off N";
  char* end = nullptr;
  const unsigned long id = std::strtoul(rest.c_str(), &end, 10);
  if (rest.empty() || (end && *end)) return "error usage: gamepatch on|off N";
  std::string why;
  if (!patches::SetEnabled(id, verb == "on", &why))
    return "error " + (why.empty() ? std::string("no patch ") + rest : why);
  return "ok " + verb + " " + rest;
}

// peek HEXADDR [N]: N (1..256, default 4) bytes of guest virtual memory as hex, as the game sees them.
std::string Peek(const std::string& args) {
  auto [a, n] = Split(args);
  char* end = nullptr;
  const unsigned long addr = std::strtoul(a.c_str(), &end, 16);
  const unsigned long size = n.empty() ? 4 : std::strtoul(n.c_str(), nullptr, 10);
  if (a.empty() || (end && *end) || !size || size > 256 || addr + size > 0x100000000ull) {
    return "error usage: peek HEXADDR [N]";
  }
  const TitleRuntime* runtime = TitleState::GetActive();
  if (!runtime) return "error no game running";
  const GuestAddressSpace& memory = *StateOf(*runtime).GetAddressSpace();
  const u8* first = memory.TryTranslateVirtual<const u8*>(u32(addr));
  const u8* last = memory.TryTranslateVirtual<const u8*>(u32(addr + size - 1));
  if (!first || !last) return "error not mapped";
  static const char* hex = "0123456789abcdef";
  std::string out = "ok ";
  for (unsigned long i = 0; i < size; ++i) {
    const u8 b = first[i];
    out += hex[b >> 4];
    out += hex[b & 15];
  }
  return out;
}

}  // namespace

std::string LiveControlCommand(const std::string& command, const std::string& args) {
  if (command == "cvar") return Setting(args);
  if (command == "cmd") return Cmd(args);
  if (command == "patch") return Patch(args);
  if (command == "gamepatch") return GamePatch(args);
  if (command == "slots") return Slots(args);
  if (command == "timescale") return Timescale(args);
  if (command == "peek") return Peek(args);
  if (command == "savepoint") return savepoint::Control(Trim(args));
  return {};
}

}  // namespace rex::kernel
