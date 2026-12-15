// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/overlay/save_states_page.cpp
 * @brief       Guide > Game > Save States: save the running game to a slot on disk and load it back.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <ui/overlay/guide_overlay.h>

#include <rex/platform.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include <rex/gpu/frame_grab.h>
#include <rex/instance_env.h>
#include <rex/logging/log_category.h>
#include <rex/module.h>
#include <rex/path_settings.h>

#include "ui/glitch_report.h"

namespace rex::ui {
namespace {

// The kernel's save points, looked up at run time: rexui may only link rexbase.
// Loads by starting the game again with REX_LOAD_SAVEPOINT (the launch-time load). An in-process load restores the
// state but the title can stall after it (BO1 Kino, 12-01; BO2 too per the gate notes). Returns only on failure.
// Drawing a thumbnail crashed BO1 in MetalImmediateDrawer::Draw (setFragmentTexture on a bad texture) the frame
// the new thumbnail appeared (12-01, engine e8b8e793 + 56908a9d). The PNG is still written next to each state.
constexpr bool kShowThumbs = false;

std::string Relaunch(const std::string& state) {
#if !defined(__APPLE__) || REX_PLATFORM_IOS
  (void)state;
  return "save states load only on macOS";
#else
  char path[4096];
  uint32_t size = sizeof path;
  if (_NSGetExecutablePath(path, &size) != 0) return "cannot find this executable";
  setenv("REX_LOAD_SAVEPOINT", state.c_str(), 1);
  for (int fd = 3; fd < static_cast<int>(sysconf(_SC_OPEN_MAX)) && fd < 65536; ++fd) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);  // sockets and locks must not survive into the new game
  }
  REXUI_INFO("[save states] restarting the game to load {}", state);
  rex::log::Flush();
  execv(path, *_NSGetArgv());
  const std::string err = std::strerror(errno);
  unsetenv("REX_LOAD_SAVEPOINT");
  return "restart failed: " + err;
#endif
}

std::string Savepoint(const char* op, const std::string& arg, unsigned timeout_ms = 0) {
  using Fn = void (*)(const char*, const char*, unsigned, std::string*);
  static const auto fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "rex_savepoint_call"));
  if (!fn) return std::string(op) == "check" ? "save points are not in this engine build" : "error no save points";
  std::string out;
  fn(op, arg.c_str(), timeout_ms, &out);
  return out;
}

struct Slot {
  const char* id;
  const char* name;
};
constexpr Slot kSlots[] = {{"quick", "Quick Slot"}, {"1", "Slot 1"}, {"2", "Slot 2"}, {"3", "Slot 3"}, {"4", "Slot 4"}};
constexpr Slot kUndo = {"undo", "Undo Last Load"};

// A worker may still be unwinding while the app's static destructors run.
// These tiny process-lifetime objects must outlive detached save jobs.
std::mutex& g_mutex = *new std::mutex;
std::string& g_status = *new std::string;  // last outcome, shown on the page
std::atomic<bool>& g_busy = *new std::atomic<bool>{false};
// state.sp path -> {file time, Check result}: Check reads the file, so once per new file.
std::map<std::string, std::pair<int64_t, std::string>>& g_checks =
    *new std::map<std::string, std::pair<int64_t, std::string>>;

void SetStatus(std::string text) {
  REXUI_INFO("[save states] {}", text);
  std::lock_guard lock(g_mutex);
  g_status = std::move(text);
}

std::filesystem::path SaveStatesDir() {
  return std::filesystem::absolute(REX_PATHS().user_root.Get()) / "save-states";
}
std::filesystem::path StateOf(const Slot& s) {
  return SaveStatesDir() / s.id / "state.sp";
}

// Why the page is greyed out, or empty when save states can be used.
std::string Blocked() {
  if (InstanceEnv())
    return "Not available while several copies of the game play together on this Mac (split screen or System "
           "Link): loading one copy would leave the others at a different moment.";
  return {};
}

// shortcut: nearest-neighbour downscale; fine for a Guide thumbnail.
GlitchImage Thumbnail(const GlitchImage& img, u32 width) {
  GlitchImage t;
  t.width = std::min(width, img.width);
  t.height = std::max<u32>(1, u32(u64(img.height) * t.width / img.width));
  t.stride = t.width * 4;
  t.rgba.resize(size_t(t.stride) * t.height);
  for (u32 y = 0; y < t.height; y++)
    for (u32 x = 0; x < t.width; x++)
      std::memcpy(&t.rgba[size_t(y) * t.stride + x * 4],
                  &img.rgba[size_t(y) * img.height / t.height * img.stride + size_t(x) * img.width / t.width * 4], 4);
  return t;
}

// Saves the running game into `s`: thumbnail first (the guest's own frame, without the Guide), then the save point
// at the next safe point (the kernel writes a temporary file and renames it over the old one).
// The last save had to keep a thread that was running game code: its load may fail.
std::atomic<bool>& g_last_save_forced = *new std::atomic<bool>{false};

std::string SaveTo(const Slot& s) {
  const auto dir = SaveStatesDir() / s.id;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  GlitchImage img;
  auto* grab = REX_INTERFACE(rex::gpu::IFrameGrab);
  const bool shot = grab && grab->GrabGuestFrame(img.width, img.height, img.stride, img.rgba) && img.width &&
                    img.height;
  std::string reply;
  for (int attempt = 0; attempt < 3; ++attempt) {
    reply = Savepoint("control", "file " + StateOf(s).string(), 30000);
    // A parked-thread lock probe can reject a save without changing game state. Retry only that
    // explicit transient condition; timeouts may mean the write is still in progress.
    if (!reply.starts_with("busy (") || reply.find("try again") == std::string::npos) break;
    if (attempt != 2) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  REXUI_INFO("[save states] save point reply: {}", reply);
  if (!reply.starts_with("ok")) return reply;
  g_last_save_forced = reply.find(" forced=0") == std::string::npos;
  if (shot) {
    WriteGlitchPng(dir / "thumb.png", Thumbnail(img, 320));
  } else {
    std::filesystem::remove(dir / "thumb.png", ec);
  }
  return {};
}

void Start(std::function<void()> job) {
  if (g_busy.exchange(true)) return;
  std::thread([job = std::move(job)] {  // detached: g_busy keeps it to one job; a quit ends it
    job();
    g_busy = false;
  }).detach();
}

std::string Check(const Slot& s) {
  const auto sp = StateOf(s);
  std::error_code ec;
  const auto t = std::filesystem::last_write_time(sp, ec);
  if (ec) return "empty";
  auto& c = g_checks[sp.string()];
  if (c.first != t.time_since_epoch().count()) c = {t.time_since_epoch().count(), Savepoint("check", sp.string())};
  return c.second;
}

std::string When(const Slot& s) {
  std::error_code ec;
  const auto t = std::filesystem::last_write_time(StateOf(s), ec);
  if (ec) return "Empty";
  const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(std::chrono::system_clock::now() + (t - std::filesystem::file_time_type::clock::now()));
  const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
  char buf[32];
  std::strftime(buf, sizeof(buf), "%b %d %H:%M", std::localtime(&tt));
  return std::format("{} ({} MB)", buf, std::filesystem::file_size(StateOf(s), ec) >> 20);
}

}  // namespace

void RegisterSaveStatesPage() {
  using namespace guide;
  Page page;
  page.id = "rex.game.save_states";
  page.title = "Save States";
  page.blade = std::string(kBladeGame);
  page.order = 50;
  page.description = "Save the whole running game to a slot and come back to that moment later, even after quitting.";
  page.build = [] {
    std::vector<Item> items;
    const std::string blocked = Blocked();
    const bool busy = g_busy.load();
    std::string status;
    {
      std::lock_guard lock(g_mutex);
      status = g_status;
    }
    // The Guide shows no group headings, so each row says what it does and the pane shows the slot.
    auto describe = [&](const Slot& s, std::string text) {
      if (!blocked.empty()) return blocked;
      text = "Slot: " + When(s) + "\n\n" + text;
      if (!status.empty()) text += "\n\nLast: " + status;
      return text;
    };
    const std::string root = SaveStatesDir().string();
    for (const Slot& s : kSlots) {
      items.push_back(Action(
                          std::string("Save to ") + s.name,
                          [s] {
                            Start([s] {
                              SetStatus(std::format("saving to {}...", s.name));
                              const std::string err = SaveTo(s);
                              SetStatus(!err.empty() ? std::format("save to {} failed: {}", s.name, err)
                                        : g_last_save_forced
                                            ? std::format("saved to {}, but the game was busy: if loading it fails, "
                                                          "save again", s.name)
                                            : std::format("saved to {}", s.name));
                            });
                          },
                          describe(s, "Save the game as it is now into this slot (replaces what the slot holds)."))
                          .InGroup("Save State")
                          .EnabledWhen([blocked, busy] { return blocked.empty() && !busy; }));
      items.back().text = [s] { return When(s); };
      if (kShowThumbs) items.back().image = root + "/" + s.id + "/thumb.png";
    }
    std::vector<Slot> loads(std::begin(kSlots), std::end(kSlots));
    loads.push_back(kUndo);
    for (const Slot& s : loads) {
      const bool undo = std::strcmp(s.id, kUndo.id) == 0;
      const std::string why = Check(s);
      std::string text = undo ? "The game as it was just before the last load. Loading it does not replace it."
                              : "Go back to this moment. The game as it is now is kept in Undo Last Load first. The "
                                "game's own save files on disk are not changed by the load.";
      if (!why.empty() && why != "empty") text = "Cannot load: " + why + ".";
      items.push_back(Action(
                          std::string(undo ? "" : "Load ") + s.name,
                          [s, undo] {
                            Start([s, undo] {
                              const std::string sp = StateOf(s).string();
                              if (const std::string bad = Savepoint("check", sp); !bad.empty()) {
                                SetStatus(std::format("{} not loaded: {}", s.name, bad));
                                return;
                              }
                              if (!undo) {
                                SetStatus("keeping the current game in Undo Last Load...");
                                if (const std::string err = SaveTo(kUndo); !err.empty()) {
                                  SetStatus(std::format("nothing loaded: could not keep an undo state ({})", err));
                                  return;
                                }
                              }
                              SetStatus(std::format("loading {}...", s.name));
                              SetStatus(std::format("load of {} failed: {}", s.name, Relaunch(sp)));
                            });
                          },
                          describe(s, text))
                          .InGroup("Load State")
                          .EnabledWhen([blocked, busy, why] { return blocked.empty() && !busy && why.empty(); }));
      items.back().text = [s] { return When(s); };
      if (kShowThumbs) items.back().image = root + "/" + s.id + "/thumb.png";
    }
    for (const Slot& s : loads) {
      items.push_back(Action(
                          std::string("Delete ") + s.name,
                          [s] {
                            std::error_code ec;
                            std::filesystem::remove_all(SaveStatesDir() / s.id, ec);
                            g_checks.erase(StateOf(s).string());
                            SetStatus(std::format("deleted {}", s.name));
                          },
                          describe(s, "Delete this slot's saved state from disk."))
                          .InGroup("Delete State")
                          .EnabledWhen([busy, s] { return !busy && std::filesystem::exists(StateOf(s)); }));
      items.back().text = [s] { return When(s); };
    }
    return items;
  };
  RegisterPage(std::move(page));
}

}  // namespace rex::ui
