// SPDX-License-Identifier: 0BSD
/**
 * rexgpu-replay: replays a captured .xtr GPU trace through the Metal Xenos driver with no game running, and
 * writes per-draw render target readbacks plus a JSON record per draw (see the replay gate README).
 *
 * v0.11 host: a headless app (ui, input, audio drivers none; gpu.driver metal) launches a placeholder title
 * whose entry only sleeps, so the Metal graphics system has a title attached, then calls
 * rex_gpu_trace_replay from the loaded rexgpu-xenos-metal module on it.
 *
 * Usage:
 *   rexgpu-replay <trace.xtr> -o <out_dir> [--label name] [--no-color] [--no-depth] [--full]
 *                 [--frames N] [--scratch 0xADDR] [--draws FIRST:COUNT] [--log-level info]
 *                 [--bench [PASSES]]   (CP timing, writes <out_dir>/bench.json)
 */

#include <dlfcn.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <rex/app/app.h>
#include <rex/apu/audio_system.h>
#include <rex/cli.h>
#include <rex/hid/input_system.h>
#include <rex/kernel/title_runtime.h>
#include <rex/setting.h>
#include <rex/ui/ui_system.h>

#include "kernel/title_entries.h"
#include "kernel/title_image.h"
#include "rex/graphics/trace/replay_api.h"

namespace {

void Usage() {
  std::fprintf(stderr,
               "usage: rexgpu-replay <trace.xtr> -o <out_dir> \n"
               "       [--label name] [--no-color] [--no-depth] [--depth-only]\n"
               "       [--full] [--frames N] [--scratch 0xADDR] [--draws FIRST:COUNT]\n"
               "       [--texcheck] [--race] [--race-frames N] [--bench [PASSES]]\n"
               "       [--log-level trace|debug|info|warn|error] [--cvar setting=value]...\n");
}


using ReplayFn = int (*)(const RexGpuTraceReplayOptions*);

class ReplayApp final : public rex::app::App {
 public:
  ReplayApp(std::filesystem::path folder, std::string log_level,
            std::vector<std::pair<std::string, std::string>> settings,
            const RexGpuTraceReplayOptions& options)
      : App("rexgpu-replay"),
        folder_(std::move(folder)),
        log_level_(std::move(log_level)),
        settings_(std::move(settings)),
        options_(options) {
    rex::test::WriteTitle(folder_ / "game");
  }

  int result = 1;

 protected:
  rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements needs;
    needs.graphics_family = rex::GraphicsFamily::kXenos;
    return needs;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  (folder_ / "game").string()));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "none"));
    REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
    if (auto r = settings.SetText(rex::SettingLayer::kTitle, "log.level", log_level_); !r) {
      std::fprintf(stderr, "log level %s: %s\n", log_level_.c_str(), r.error().message.c_str());
    }
    for (const auto& [name, value] : settings_) {
      if (auto r = settings.SetText(rex::SettingLayer::kTitle, name, value); !r) {
        return r;
      }
    }
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "metal");
  }

  rex::Result<void> OnInit() override {
    // The title only sleeps; attaching it gives the Metal graphics system its command processor.
    rex::kernel::TitleRuntime runtime(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    REX_TRY_VOID(runtime.Load());
    REX_TRY_VOID(runtime.Launch());
    // The module loader opens drivers RTLD_LOCAL; the already loaded library is found by name.
    void* module = dlopen("librexgpu-xenos-metal.dylib", RTLD_NOLOAD | RTLD_LAZY);
    auto* replay = reinterpret_cast<ReplayFn>(
        dlsym(module ? module : RTLD_DEFAULT, "rex_gpu_trace_replay"));
    if (!replay) {
      runtime.Unload();
      return rex::Err(rex::ErrorCategory::kRuntime, "rex_gpu_trace_replay not found (Metal driver not loaded?)");
    }
    result = replay(&options_);
    runtime.Unload();
    return rex::Ok();
  }

 private:
  std::filesystem::path folder_;
  std::string log_level_;
  std::vector<std::pair<std::string, std::string>> settings_;
  RexGpuTraceReplayOptions options_;
};

}  // namespace

int main(int argc, char** argv) {
  std::string trace_path, out_dir = "replay_out", label;
  std::string log_level = "info";
  uint32_t race_frames = 0;
  uint32_t bench_iterations = 0;
  uint32_t flags = kRexGpuTraceReplayReadbackColor | kRexGpuTraceReplayReadbackDepth;
  uint32_t frames = 0, scratch = 0, first_draw = 0, draw_count = 0;
  std::vector<std::pair<std::string, std::string>> cvars;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        Usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "-o" || a == "--out") {
      out_dir = next();
    } else if (a == "--plugin" || a == "--backend") {
      next();  // v0.11: always the Metal driver linked as a module; kept for old gate command lines
    } else if (a == "--label") {
      label = next();
    } else if (a == "--no-color") {
      flags &= ~kRexGpuTraceReplayReadbackColor;
    } else if (a == "--no-depth") {
      flags &= ~kRexGpuTraceReplayReadbackDepth;
    } else if (a == "--depth-only") {
      flags |= kRexGpuTraceReplayDepthOnlyDraws;
    } else if (a == "--full") {
      flags |= kRexGpuTraceReplayFullImages;
    } else if (a == "--texcheck") {
      flags |= kRexGpuTraceReplayTexCheck;
    } else if (a == "--race") {
      flags |= kRexGpuTraceReplayTexCheck | kRexGpuTraceReplayRace;
    } else if (a == "--bench") {
      // CP benchmark: no readback; optional pass count.
      flags = (flags & ~(kRexGpuTraceReplayReadbackColor | kRexGpuTraceReplayReadbackDepth)) |
              kRexGpuTraceReplayBench;
      if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
        bench_iterations = uint32_t(std::stoul(next()));
      }
    } else if (a == "--race-frames") {
      race_frames = uint32_t(std::stoul(next()));
    } else if (a == "--frames") {
      frames = uint32_t(std::stoul(next()));
    } else if (a == "--scratch") {
      scratch = uint32_t(std::stoul(next(), nullptr, 0));
    } else if (a == "--draws") {
      std::string v = next();
      auto colon = v.find(':');
      first_draw = uint32_t(std::stoul(v.substr(0, colon)));
      draw_count = colon == std::string::npos ? 1 : uint32_t(std::stoul(v.substr(colon + 1)));
    } else if (a == "--log-level") {
      log_level = next();
    } else if (a == "--cvar") {
      std::string v = next();
      auto eq = v.find('=');
      if (eq == std::string::npos) {
        Usage();
        return 2;
      }
      cvars.emplace_back(v.substr(0, eq), v.substr(eq + 1));
    } else if (a == "-h" || a == "--help") {
      Usage();
      return 0;
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      Usage();
      return 2;
    } else {
      trace_path = a;
    }
  }
  if (trace_path.empty()) {
    Usage();
    return 2;
  }
  if (label.empty()) {
    label = "metal";
  }
  if ((flags & kRexGpuTraceReplayBench) && (flags & kRexGpuTraceReplayTexCheck)) {
    // The texture check turns the Metal draw queue off, a different CP path.
    std::fprintf(stderr, "--bench cannot be combined with --texcheck or --race\n");
    return 2;
  }
  if (flags & kRexGpuTraceReplayTexCheck) {
    // The texture check compares each draw's bound textures with guest memory
    // as the draw is executed. The Metal plugin queues draws and loads their
    // textures at the queue flush, so a guest write recorded between two
    // queued draws would be checked before the load that serves it (a false
    // "stale"). Materialize every draw at once, as the other backends do.
    // An explicit REX_METAL_NO_DRAW_QUEUE in the environment wins.
    setenv("REX_METAL_NO_DRAW_QUEUE", "1", 0);
  }
  if (flags & kRexGpuTraceReplayRace) {
    // Race mode moves recorded guest writes earlier (into texture load
    // windows). A write moved ahead of a memexport whose range it overlaps
    // is then overwritten by the Metal plugin's memexport readback (GPU
    // buffer copied back to guest RAM), which the game never saw: guest
    // memory diverges from the trace and the check reports false stales.
    // An explicit REX_METAL_MEMEXPORT_READBACK in the environment wins.
    setenv("REX_METAL_MEMEXPORT_READBACK", "0", 0);
  }

  const std::filesystem::path folder =
      std::filesystem::temp_directory_path() / ("rexgpu-replay-" + std::to_string(getpid()));
  std::filesystem::create_directories(folder);

  RexGpuTraceReplayOptions options{};
  options.struct_size = sizeof(options);
  options.trace_path = trace_path.c_str();
  options.output_dir = out_dir.c_str();
  options.backend_label = label.c_str();
  options.flags = flags;
  options.max_frames = frames;
  options.scratch_address = scratch;
  options.first_draw = first_draw;
  options.draw_count = draw_count;
  options.race_frames = race_frames;
  options.bench_iterations = bench_iterations;

  ReplayApp app(folder, log_level, std::move(cvars), options);
  int result = 1;
  if (auto started = app.Init(rex::CLIArgList::Parse(std::vector<std::string>{})); started) {
    result = app.result;
  } else {
    std::fprintf(stderr, "rexgpu-replay: %s\n", started.error().message.c_str());
  }
  app.Shutdown();
  std::error_code ec;
  std::filesystem::remove_all(folder, ec);
  std::fflush(stdout);
  // Module static destructors may run after Shutdown; exit as the v0.10 host did.
  std::_Exit(result);
}
