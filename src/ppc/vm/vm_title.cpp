/**
 * @file        ppc/vm/vm_title.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// The VM title app: boots a retail XEX on the real runtime (kernel, XAM, guest memory, threads)
// with every guest instruction run by rexppc-vm, so no recompiled code is loaded. By default it is
// a full title app (window, GPU, audio, input); --vm-headless drops those for tool runs. The
// arguments are listed in rex/ppc/vm/vm_title.h. ppc-vm-runner and iOS hosts both enter it through
// rex_ios_run_title_vm.

#include <rex/apu/audio_system.h>
#include <rex/app/title_app.h>
#include <rex/cli.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/path_settings.h>
#include <rex/ppc/image.h>
#include <rex/ppc/vm/vm_runtime_bridge.h>
#include <rex/ppc/vm/vm_title.h>
#include <rex/game_info.h>
#include <rex/setting.h>
#include <rex/ui/ios_host_surface_c.h>
#include <rex/ui/ui_system.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Options {
  std::filesystem::path game;
  std::filesystem::path home;  // empty: keep the app's own roots (--user_data_root and so on)
  std::filesystem::path report;
  int seconds = 0;  // 0: run until the title exits
  bool scan = false;
  bool count = false;
  bool fuse = true;
  bool headless = false;
  bool gpu = false;
};

Options g_options;
std::chrono::steady_clock::time_point g_quit_asked;  // set once Finish asks to quit
std::atomic<bool> g_quit_done{false};

const rex::ppc::PPCImage kNoCode{};  // tool mode: the runtime loads the XEX, the VM runs it

/** Static decode of every .pdata function: how many instructions the VM lowers. */
void Scan(rex::ppc::vm::RuntimeBridge& bridge, uint8_t* base, uint32_t code_end, std::FILE* out) {
  const auto& fns = bridge.functions();
  struct Miss {
    uint64_t count = 0;
    uint32_t example = 0;
  };
  std::map<std::pair<uint32_t, uint32_t>, Miss> missing;
  uint64_t total = 0, lowered = 0, zero = 0;
  for (size_t i = 0; i < fns.size(); ++i) {
    // shortcut: a function ends where the next .pdata function starts, padding included.
    const uint32_t end = i + 1 < fns.size() ? fns[i + 1] : code_end;
    for (uint32_t pc = fns[i]; pc < end; pc += 4) {
      uint32_t w;
      std::memcpy(&w, base + pc, 4);
      w = std::byteswap(w);
      if (w == 0) {
        ++zero;
        continue;
      }
      ++total;
      if (rex::ppc::vm::Vm::CanLower(w)) {
        ++lowered;
        continue;
      }
      const uint32_t op = w >> 26;
      uint32_t xo = 0;
      if (op == 31 || op == 19 || op == 63)
        xo = (w >> 1) & 0x3FF;
      else if (op == 59)
        xo = (w >> 1) & 0x1F;
      else if (op == 4)
        xo = (w & 0x3F) >= 32 ? (w & 0x3F) : (w & 0x7FF);
      else if (op == 5 || op == 6)
        xo = w & 0x7F0;
      else if (op == 30)
        xo = (w >> 1) & 0xF;
      auto& m = missing[{op, xo}];
      if (!m.count++)
        m.example = w;
    }
  }
  std::vector<std::pair<std::pair<uint32_t, uint32_t>, Miss>> sorted(missing.begin(),
                                                                     missing.end());
  std::ranges::sort(sorted,
                    [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
  std::fprintf(out, "== ppc-vm static decode of %zu .pdata functions ==\n", fns.size());
  std::fprintf(out, "instructions %llu, lowered %llu (%.2f%%), zero padding words %llu\n",
               static_cast<unsigned long long>(total), static_cast<unsigned long long>(lowered),
               total ? 100.0 * double(lowered) / double(total) : 0.0,
               static_cast<unsigned long long>(zero));
  std::fprintf(out, "missing encodings by primary/xo (count, example word):\n");
  for (const auto& [key, m] : sorted)
    std::fprintf(out, "  primary %2u xo %4u  %8llu  0x%08X\n", key.first, key.second,
                 static_cast<unsigned long long>(m.count), m.example);
}

class VmTitleApp : public rex::app::TitleApp {
 public:
  VmTitleApp() : TitleApp("ppc-vm", kNoCode) {}

 protected:
  rex::AppSysRequirements GetRequirements() const override {
    if (!g_options.headless)
      return TitleApp::GetRequirements();
    // --vm-gpu: a Xenos GPU drains the ring buffer and raises the vblank and swap interrupts the
    // title waits on. No window, audio or input.
    return {.graphics_family =
                g_options.gpu ? rex::GraphicsFamily::kXenos : rex::GraphicsFamily::kNone};
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(TitleApp::OnConfigure(settings));
    if (!g_options.home.empty()) {
      const auto home = std::filesystem::absolute(g_options.home);
      std::filesystem::create_directories(home);
      REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, home.string()));
      REX_TRY_VOID(
          REX_PATHS().user_root.SetText(rex::SettingLayer::kTitle, (home / "user").string()));
    }
    if (g_options.headless) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
      REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "none"));
      REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
      if (!g_options.gpu)
        REX_TRY_VOID(GetGraphics().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
    }
    if (!g_options.game.empty())
      REX_TRY_VOID(GetTitleRuntime().GetTitlePaths().game_root.Set(g_options.game));
    return rex::Ok();
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    REX_TRY_VOID(bridge_.Install(title));
    std::fprintf(stderr,
                 "[ppc-vm] bridge installed: entry 0x%08X, %zu .pdata functions, %u guest "
                 "entries of %u slots\n",
                 bridge_.entry_point(), bridge_.functions().size(), bridge_.EntryCount(),
                 rex::ppc::vm::kGuestEntrySlots);
    if (g_options.scan) {
      uint32_t end = bridge_.functions().empty() ? 0 : bridge_.functions().back() + 4;
      Scan(bridge_, title.GetMembase().GetBase(), end, stdout);
      std::fflush(stdout);
      std::_Exit(0);
    }
    started_ = std::chrono::steady_clock::now();
    if (g_options.seconds > 0) {
      watchdog_ = std::thread([this] {
        // Every 5 s: guest frames presented (VdSwap calls) per second and process CPU time per
        // second of wall time (100% = one core busy).
        using steady = std::chrono::steady_clock;
        const auto end = steady::now() + std::chrono::seconds(g_options.seconds);
        auto last = steady::now();
        uint64_t last_swaps = 0;
        std::clock_t last_cpu = std::clock();
        while (last < end) {
          const auto next = std::min(last + std::chrono::seconds(5), end);
          std::this_thread::sleep_until(next);
          uint64_t swaps = 0;
          for (const auto& imp : bridge_.Imports())
            if (imp.name == "VdSwap")
              swaps = imp.calls;
          const std::clock_t cpu = std::clock();
          const double wall = std::chrono::duration<double>(next - last).count();
          std::fprintf(stdout, "[ppc-vm] t=%.0f s  swaps %llu  fps %.1f  cpu %.0f%%\n",
                       std::chrono::duration<double>(next - started_).count(),
                       static_cast<unsigned long long>(swaps), double(swaps - last_swaps) / wall,
                       100.0 * double(cpu - last_cpu) / CLOCKS_PER_SEC / wall);
          std::fflush(stdout);
          last = next;
          last_swaps = swaps;
          last_cpu = cpu;
        }
        Finish("time limit reached");
      });
      watchdog_.detach();
    }
    return rex::Ok();
  }

  void OnTitleExit(rex::kernel::TitleExitReason reason) override {
    // A timed or headless run reports and stops; a player's run asks to restart or exit as usual.
    if (g_options.seconds > 0 || g_options.headless)
      Finish("title exited");
    else
      TitleApp::OnTitleExit(reason);
  }

 private:
  void Finish(const char* why) {
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
    std::fprintf(stdout, "[ppc-vm] stopping after %.1f s: %s\n", secs, why);
    bridge_.WriteReport(stdout);
    if (!g_options.report.empty()) {
      if (std::FILE* f = std::fopen(g_options.report.string().c_str(), "w")) {
        std::fprintf(f, "stopped after %.1f s: %s\n", secs, why);
        bridge_.WriteReport(f);
        std::fclose(f);
      }
    }
    std::fflush(stdout);
    std::fflush(stderr);
    // Quit the way an iOS host does. Guest threads leave the VM at their next loop edge; the
    // fallback only fires if something else holds the shutdown up.
    g_quit_asked = std::chrono::steady_clock::now();
    std::thread([] {
      std::this_thread::sleep_for(std::chrono::seconds(10));
      if (g_quit_done.load())
        return;
      std::fprintf(stderr, "[ppc-vm] shutdown still running after 10 s, exiting\n");
      std::_Exit(3);
    }).detach();
    rex_ios_request_shutdown();
  }

  rex::ppc::vm::RuntimeBridge bridge_{
      rex::ppc::vm::VmOptions{.fuse = g_options.fuse, .count_insns = g_options.count}};
  std::thread watchdog_;
  std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

int VmTitleEntry(const rex::CLIArgList& args) {
  g_options = {};
  g_quit_asked = {};
  g_quit_done = false;
  std::vector<std::string> rest;
  for (const std::string& a : args.GetAll()) {
    auto value = [&](std::string_view key) -> std::optional<std::string> {
      return a.starts_with(key) ? std::optional(a.substr(key.size())) : std::nullopt;
    };
    if (auto v = value("--vm-game="))
      g_options.game = *v;
    else if (auto h = value("--vm-home="))
      g_options.home = *h;
    else if (auto r = value("--vm-report="))
      g_options.report = *r;
    else if (auto s = value("--vm-seconds="))
      g_options.seconds = std::atoi(s->c_str());
    else if (a == "--vm-scan")
      g_options.scan = g_options.headless = true;
    else if (a == "--vm-count")
      g_options.count = true;
    else if (a == "--vm-no-fuse")
      g_options.fuse = false;
    else if (a == "--vm-headless")
      g_options.headless = true;
    else if (a == "--vm-gpu")
      g_options.gpu = true;
    else
      rest.push_back(a);
  }
  VmTitleApp app;
  if (app.Init(rex::CLIArgList::Parse(rest)) && app.LaunchTitle())
    app.Run();
  const int code = app.Shutdown();
  g_quit_done = true;
  if (g_quit_asked != std::chrono::steady_clock::time_point{})
    std::fprintf(
        stdout, "[ppc-vm] clean shutdown took %.0f ms\n",
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_quit_asked)
            .count());
  return code;
}

}  // namespace

extern "C" int rex_ios_run_title_vm(int argc, char** argv) {
  return rex::app::detail::RunGuarded([&] {
    // Same as REX_TITLE_DYLIB: no game registration from a library loaded earlier applies here.
    rex::ResetGame();
    rex::SetGameRegistrar(nullptr);
    const int code = VmTitleEntry(rex::CLIArgList::Parse(argc, argv));
    rex::ResetGame();
    return code;
  });
}
