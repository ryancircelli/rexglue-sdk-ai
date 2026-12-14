/**
 * @remarks     Derived from Xenia's ui/windowed_app (Ben Vanik, 2020).
 */

#include <rex/app/title_app.h>

#include <filesystem>
#include <format>
#include <string>

#include <rex/platform.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_exit.h>
#include <rex/game_info.h>
#include <rex/launch_request.h>
#include <rex/split_screen.h>
#include <rex/platform/file.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <optional>
#include <rex/ui/ios_host_surface_c.h>
#include <rex/ui/ui_system.h>

#include "app/lifecycle.h"
#include "ui/ui_control.h"

#if REX_PLATFORM_WIN32
#include <objbase.h>
#include <shellapi.h>
#endif

namespace rex {
namespace app::detail {

#if REX_PLATFORM_WIN32
bool InitializeCOM() {
  return SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
}

void ShutdownCOM() {
  CoUninitialize();
}
#else
bool InitializeCOM() {
  return false;
}

void ShutdownCOM() {}
#endif

}  // namespace app::detail
}  // namespace rex

namespace rex::app {

namespace {

std::string ExitMessage(rex::kernel::TitleExitReason reason) {
  switch (reason) {
    case rex::kernel::TitleExitReason::kNormalExit:
      return "The title has exited.";
    case rex::kernel::TitleExitReason::kHardExit:
      return "The title returned to the dashboard.";
    case rex::kernel::TitleExitReason::kTitleDataError:
      return "The title could not read its data from the disc.";
    case rex::kernel::TitleExitReason::kBugCheck:
      return "The title stopped with a system error.";
  }
  return "The title has exited.";
}

}  // namespace

struct TitleApp::State {
  explicit State(const ppc::PPCImage& image) : runtime(image) {}

  rex::kernel::TitleRuntime runtime;
  ScopeGuard exit_guard;
  bool com_initialized = false;
  bool unloading = false;
  bool stopped = false;
};

TitleApp::TitleApp(std::string_view app_name, const ppc::PPCImage& image)
    : App(app_name), state_(std::make_unique<State>(image)) {
  state_->com_initialized = ::rex::app::detail::InitializeCOM();
}

TitleApp::~TitleApp() {
  if (state_->com_initialized) {
    ::rex::app::detail::ShutdownCOM();
  }
}

rex::kernel::TitleRuntime& TitleApp::GetTitleRuntime() {
  return state_->runtime;
}

AppSysRequirements TitleApp::GetRequirements() const {
  AppSysRequirements needs;
  needs.graphics_family = GraphicsFamily::kXenos;
  needs.audio = true;
  needs.input = true;
  needs.ui = true;
  return needs;
}

void TitleApp::OnRun() {
  if (IsShutdownRequested()) {
    return;
  }
  while (RunFrame()) {}
}

Result<void> TitleApp::LaunchTitle() {
#if REX_PLATFORM_IOS
  std::fprintf(stderr, "[ios] TitleApp::LaunchTitle enter\n");
  std::fflush(stderr);
#endif
  if (IsShutdownRequested() || state_->unloading || state_->stopped) {
    return Ok();
  }
  const auto failure = [this](std::string_view message) {
    return Fail("title", Error(ErrorCategory::kRuntime, std::string(message)));
  };
  rex::kernel::TitleRuntime& title = state_->runtime;
  const std::filesystem::path game_root = title.GetTitlePaths().game_root.Get();
  if (game_root.empty()) {
    return failure("--game_data_root was not provided");
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(game_root, ec) &&
      !std::filesystem::is_regular_file(game_root, ec)) {
    return failure(std::format("--game_data_root {} does not exist", game_root.string()));
  }

  SetPhase(AppPhase::kTitleLaunch);
  const auto launched = [&]() -> Result<void> {
    if (auto loaded = title.Load(); !loaded) {
      return failure(loaded.error().message);
    }
    state_->exit_guard = title.OnTitleExit([this](rex::kernel::TitleExitReason reason) {
      GetUI().PostTask([this, reason] { OnTitleExit(reason); });
    });
    if (auto hooked = OnTitleLaunch(title); !hooked) {
      title.Unload();
      return Fail("OnTitleLaunch", hooked.error());
    }
    title.SetLaunchHold(
        [this](std::function<void()> start) { return OnHoldModuleLaunch(std::move(start)); });
    if (auto started = title.Launch(); !started) {
      title.Unload();
      return failure(started.error().message);
    }
    return Ok();
  }();
  SetPhase(launched ? AppPhase::kTitleRunning : AppPhase::kRunning);
#if REX_PLATFORM_IOS
  std::fprintf(stderr, "[ios] TitleApp::LaunchTitle done (ok=%d)\n", launched ? 1 : 0);
  std::fflush(stderr);
#endif
  return launched;
}

void TitleApp::UnloadTitle() {
  state_->unloading = true;
  SetPhase(AppPhase::kTitleStop);
  GetUI().CancelPrompts();
  state_->runtime.Unload();
  SetPhase(AppPhase::kRunning);
  state_->unloading = false;
}

void TitleApp::RestartTitle() {
  if (IsShutdownRequested() || state_->unloading || state_->stopped) {
    return;
  }
  UnloadTitle();
  if (!LaunchTitle()) {
    ::rex::app::RequestShutdown(1);
  }
}

Result<void> TitleApp::OnTitleLaunch(rex::kernel::TitleRuntime&) {
  return Ok();
}

bool TitleApp::OnHoldModuleLaunch(std::function<void()>) {
  return false;
}

namespace {
// The package binary the ended title asked for, run by FinishHandover once the app has shut down.
std::mutex g_handover_mutex;
std::optional<std::pair<std::filesystem::path, rex::LaunchRequest>> g_handover;

std::string LowerFileName(std::string_view path) {
  if (const size_t cut = path.find_last_of("\\/:"); cut != std::string_view::npos) path.remove_prefix(cut + 1);
  std::string name(path);
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
  return name;
}
}  // namespace

namespace detail {
void FinishHandover(char** argv) {
  std::optional<std::pair<std::filesystem::path, rex::LaunchRequest>> next;
  {
    std::lock_guard lock(g_handover_mutex);
    next.swap(g_handover);
  }
  // A title restarting its executable keeps this pid, so a split-screen group survives the hand-over.
  if (next) rex::HandOver(next->first, next->second, argv);
  // Copy 0 of a split-screen group stops its copies; a Split Screen request becomes N copies or solo.
  rex::split_screen::Finish(argv);
}
}  // namespace detail

void TitleApp::OnTitleExit(rex::kernel::TitleExitReason reason) {
  if (state_->unloading || state_->stopped) {
    return;
  }
  // XamLoaderLaunchTitle of another executable of this package: shut down, then become its binary.
  if (auto request = rex::TakeLaunchRequest()) {
    const std::string want = LowerFileName(request->path);
#if REX_PLATFORM_IOS
    // iOS forbids execv(). Stage the full LaunchRequest (flags + binary launch data) in librexbase
    // and publish the target module basename for the Swift host loop to dlopen & re-run in-process.
    if (!want.empty()) {
      REXLOG_INFO("[ios-relaunch] XamLoaderLaunchTitle -> module '{}' (flags={:#x}, data={} bytes)",
                  want, request->flags, request->data.size());
      rex::StageIncomingLaunch(*request);
      rex_ios_set_pending_relaunch(want.c_str(), "");
      ::rex::app::RequestShutdown(0);
      return;
    }
#endif
    for (const auto& [file, binary] : rex::Game().launch_modules) {
      if (LowerFileName(file) != want) continue;
      {
        std::lock_guard lock(g_handover_mutex);
        g_handover.emplace(rex::platform::GetExecutableFolder() / binary, std::move(*request));
      }
      ::rex::app::RequestShutdown(0);
      return;
    }
    // The title relaunching its own executable (BO2 switching to Zombies, BO1 back to the campaign): become this binary
    // again, with the launch data.
    const std::string& own = rex::Game().executable;
    if (want == LowerFileName(own.empty() ? std::string_view("default.xex") : std::string_view(own))) {
      {
        std::lock_guard lock(g_handover_mutex);
        g_handover.emplace(rex::platform::GetExecutablePath(), std::move(*request));
      }
      ::rex::app::RequestShutdown(0);
      return;
    }
  }
#if REX_PLATFORM_IOS
  // On iOS, exiting a title returns cleanly to the Swift host launcher instead of blocking on a
  // desktop Restart/Exit ImGui prompt.
  ::rex::app::RequestShutdown(0);
  return;
#endif
  if (IsShutdownRequested() || !GetUI().HasWindow()) {
    ::rex::app::RequestShutdown(0);
    return;
  }
  GetUI().ShowPrompt(
      {.title = "Title exited", .body = ExitMessage(reason), .buttons = {"Restart", "Exit"}},
      [this](const ui::PromptResult& result) {
        if (result.canceled) {
          return;
        }
        if (result.button == 0) {
          GetUI().PostTask([this] { RestartTitle(); });
        } else {
          ::rex::app::RequestShutdown(0);
        }
      });
}

void TitleApp::ReportError(std::string_view message) {
  App::ReportError(message);
  if (rex::ui::IUISystem* ui = FindUI(); ui && ui->HasWindow()) {
    ui->ShowMessage(MessageType::kError, GetName(), message);
    return;
  }
  if (!IsHeadlessRequested()) {
    detail::ShowStartupBox(MessageType::kError, std::format("{}\n\n{}", GetName(), message));
  }
}

platform::CrashReporterOptions TitleApp::GetCrashOptions() {
  const rex::ui::IUISystem* ui = FindUI();
  return {.show_dialog = (ui && ui->HasWindow()) || !IsHeadlessRequested()};
}

void TitleApp::OnStop() {
  state_->stopped = true;
  if (rex::ui::IUISystem* ui = FindUI()) {
    GetControlFactory().Get<ui::IUIControl>()->EndFrameLoop();
    ui->CancelPrompts();
  }
  state_->runtime.Unload();
}

void TitleApp::OnRelease() {
  if (state_->com_initialized) {
    ::rex::app::detail::ShutdownCOM();
    state_->com_initialized = false;
  }
}

}  // namespace rex::app
