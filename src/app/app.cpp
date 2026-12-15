#include <rex/app/app.h>
#include <rex/game_info.h>
#include <rex/path_settings.h>
#include <rex/instance_env.h>
#include <rex/split_screen.h>
#include <rex/kernel/game_patches.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <thread>

#include "gpu/graphics_control.h"
#include "kernel/kernel_control.h"
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/apu/audio_system.h>
#include <rex/driver.h>
#include <rex/driver_module.h>
#include <rex/app_info.h>
#include <rex/init.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/ui/ui_system.h>
#include <rex/string/text.h>
#include <rex/utility.h>

#include "ui/ui_control.h"
#include <rex/version.h>

#include "app/lifecycle.h"
#include "base/settings/settings_control.h"
#include "base/logger_control.h"
#include "app/command_line.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace rex::app {
namespace {

constexpr u32 kFrameWaitMs = 16;

// Several copies of one game on this machine (REX_INSTANCE, rex/instance_env.h). Runs after the command line, so it
// moves the launcher's own paths too: copy i keeps its profile, saves, settings, caches and log under
// <user>/instances/<i>; the first start seeds its settings from the main file and its shader cache from the main
// cache. With REX_INSTANCE_COUNT the copies tile the display, so none starts full screen.
Result<void> ApplyInstance(SettingsRegistry& settings, std::string_view app_name) {
  if (!InstanceEnv() && !InstanceCountEnv()) return Ok();
  const int index = InstanceIndex();
  if (index < 0) {
    return Err(ErrorCategory::kConfig, std::format("REX_INSTANCE must be a number from 0 to {}, not '{}'",
                                                   kMaxInstanceIndex, InstanceEnv() ? InstanceEnv() : ""));
  }
  const int count = InstanceCountEnv() ? InstanceCount() : 0;
  if (count < 0 || (count && index >= count)) {
    return Err(ErrorCategory::kConfig,
               std::format("REX_INSTANCE_COUNT must be a number from 2 to {} above REX_INSTANCE ({}), not '{}'",
                           kMaxInstanceCount, index, InstanceCountEnv()));
  }
  PathSettings& paths = REX_PATHS();
  const std::filesystem::path main_user = paths.user_root.Get();
  const std::filesystem::path main_cache = paths.cache_root.Get();
  const std::filesystem::path main_config = paths.config_file.Get();
  const std::filesystem::path user = InstanceFolder(main_user, index);
  const bool default_cache = main_cache == main_user / "cache";
  const std::filesystem::path cache =
      main_cache.empty() ? main_cache : default_cache ? user / "cache" : InstanceFolder(main_cache, index);
  const std::filesystem::path config =
      main_config.parent_path() == user ? main_config : user / main_config.filename();
  std::error_code ec;
  std::filesystem::create_directories(user, ec);
  if (ec) return Err(ErrorCategory::kIO, std::format("cannot create {}: {}", user.string(), ec.message()));
  if (config != main_config && !std::filesystem::exists(config, ec) && std::filesystem::exists(main_config, ec)) {
    std::filesystem::copy_file(main_config, config, ec);
    if (ec) REXLOG_WARN("copy {}: settings not seeded from {}: {}", index, main_config.string(), ec.message());
  }
  // Only the default layout: a custom cache root already holds the copies' folders inside itself.
  if (default_cache && !std::filesystem::exists(cache, ec) && std::filesystem::is_directory(main_cache, ec)) {
    // shortcut: a plain recursive copy (APFS copies files lazily only through clonefile); a failed seed only costs
    // shader compile time.
    std::filesystem::copy(main_cache, cache, std::filesystem::copy_options::recursive, ec);
  }
  const auto set = [&settings](std::string_view name, const std::string& value) -> Result<void> {
    if (auto done = settings.SetText(SettingLayer::kCommandLine, name, value); !done) return done;
    return Ok();
  };
  REX_TRY_VOID(set("app.user_root", user.string()));
  if (!cache.empty()) REX_TRY_VOID(set("app.cache_root", cache.string()));
  REX_TRY_VOID(set("app.config_file", config.string()));
  // Copies started in one second would share the launcher's time-stamped log file.
  const std::string copy = "-copy" + std::to_string(index);
  if (auto log_name = settings.Find("log.file_name"); log_name) {
    const std::filesystem::path name = (*log_name)->GetText();
    if (name.empty()) {
      REX_TRY_VOID(set("log.file_name", std::string(app_name) + copy));
    } else if (name.stem().string().find(copy) == std::string::npos) {
      REX_TRY_VOID(set("log.file_name", (name.parent_path() / (name.stem().string() + copy)).string() +
                                            name.extension().string()));
    }
  }
  if (auto lock = settings.Find("app.single_instance"); lock && !(*lock)->GetText().empty()) {
    REX_TRY_VOID(set("app.single_instance", (*lock)->GetText() + copy));
  }
  if (count) REX_TRY_VOID(set("ui.fullscreen", "false"));
  REXLOG_INFO("copy {}{}: user folder {}", index, count ? std::format(" of {}", count) : std::string(),
              user.string());
  return Ok();
}

std::string DescribeLimit(u64 value) {
  return value == std::numeric_limits<u64>::max() ? "unlimited" : std::to_string(value);
}

void LogOpenFileLimit() {
  const auto raised = platform::RaiseOpenFileLimit();
  if (!raised) {
    REXLOG_WARN("cannot raise the open file limit, {}", raised.error().message);
    return;
  }
  if (raised->hard == 0) {
    return;
  }
  if (raised->after > raised->before) {
    REXLOG_INFO("open file limit raised from {} to {}, hard limit {}",
                DescribeLimit(raised->before), DescribeLimit(raised->after),
                DescribeLimit(raised->hard));
  } else {
    REXLOG_INFO("open file limit is {}, hard limit {}", DescribeLimit(raised->after),
                DescribeLimit(raised->hard));
  }
}

}  // namespace

namespace detail {

#if REX_PLATFORM_WIN32
CLIArgList GetWindowsCommandLine() {
  i32 count = 0;
  LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count);
  if (!wide) {
    return CLIArgList::Parse(std::span<const std::string>{});
  }
  std::vector<std::string> args;
  for (i32 index = 1; index < count; ++index) {
    args.push_back(rex::string::ToUTF8(reinterpret_cast<const char16_t*>(wide[index])));
  }
  LocalFree(static_cast<HLOCAL>(wide));
  return CLIArgList::Parse(args);
}
#endif

int ReportEntryFailure(const char* what) noexcept {
  std::fprintf(stderr, "unhandled exception, %s\n", what);
  return 1;
}

}  // namespace detail

class AppInfoModule final : public IModule {
 public:
  explicit AppInfoModule(IAppInfo& info) : info_(info) {}

  std::string_view GetName() const override { return "appinfo"; }
  [[nodiscard]] Result<void> Connect(IInterfaceFactory&) override { return Ok(); }
  void Disconnect() override {}
  [[nodiscard]] Result<void> Init() override { return Ok(); }
  void Shutdown() override {}
  IInterface* QueryInterface(std::string_view name, u32 version) override {
    return FindModuleInterface<IAppInfo>(info_, name, version);
  }

 private:
  IAppInfo& info_;
};

struct App::State final : IAppInfo {
  enum class Stage : u8 { kNone, kStarted, kShutdown };

  std::string name;
  std::atomic<AppPhase> phase{AppPhase::kStart};
  CLIArgList args;
  std::vector<std::string> positionals;
  std::optional<platform::InstanceLock> lock;
  Stage stage = Stage::kNone;
  bool failed = false;
  bool error_reported = false;
  bool registered = false;
  bool signals = false;
  bool init_done = false;
  bool headless = false;
  bool on_init_done = false;
  bool ended_early = false;
  i32 final_code = 0;
  AppSysRequirements needs;
  IInterfaceFactory* private_host = nullptr;
  ILogger* logger = nullptr;
  rex::apu::IAudioSystem* audio = nullptr;
  rex::hid::IInputSystem* input = nullptr;
  rex::gpu::IGraphicsSystem* graphics = nullptr;
  gpu::IGraphicsControl* graphics_control = nullptr;
  rex::ui::IUISystem* ui = nullptr;
  ui::IUIControl* ui_control = nullptr;
  std::vector<IModule*> code_modules;
  AppInfoModule info_module{*this};

  const AppSysRequirements& GetRequirements() const override { return needs; }

  std::string_view GetAppName() const override { return name; }

  void DetectHeadless() {
    if (ui && ui->GetSettings().driver.Get() == "none") {
      headless = true;
    }
    const std::span<const std::string> all = args.GetAll();
    for (size_t i = 0; i < all.size(); ++i) {
      if (all[i] == "--ui.driver=none" ||
          (all[i] == "--ui.driver" && i + 1 < all.size() && all[i + 1] == "none")) {
        headless = true;
      }
    }
  }

  void ForgetSystems() {
    private_host = nullptr;
    logger = nullptr;
    audio = nullptr;
    input = nullptr;
    graphics = nullptr;
    graphics_control = nullptr;
    ui = nullptr;
    ui_control = nullptr;
  }

  static void DrainNotices(ISettingsRegistryControl& control) {
    for (const std::string& notice : control.TakeNotices()) {
      REXLOG_WARN("{}", notice);
    }
  }
};

namespace {

std::filesystem::path DefaultRoot(const std::string& name) {
  const std::filesystem::path root = platform::GetAppRoot(name);
  return root.empty() ? platform::GetExecutableFolder() : root;
}

}  // namespace

App::App(std::string_view name) : SettingOwner("app"), state_(std::make_unique<State>()) {
  state_->name = name;
}

App::~App() {
  if (state_->stage == State::Stage::kStarted) {
    try {
      Shutdown();
    } catch (const std::exception& error) {
      REXLOG_ERROR("Shutdown from the destructor failed, {}", error.what());
    } catch (...) {
      REXLOG_ERROR("Shutdown from the destructor failed with an unknown exception");
    }
  }
  if (state_->stage != State::Stage::kNone && detail::ReleaseInitOwner(this)) {
    rex::Shutdown();
  }
}

std::string_view App::GetName() const {
  return state_->name;
}

AppPhase App::GetPhase() const {
  return state_->phase.load();
}

void App::SetPhase(AppPhase phase) {
  state_->phase = phase;
}

std::span<const std::string> App::GetArgs() const {
  return state_->positionals;
}

void App::RequestShutdown() {
  rex::app::RequestShutdown(0);
}

void App::RequestRestart() {
  rex::app::RequestRestart();
}

AppSysRequirements App::GetRequirements() const {
  return {};
}

Result<void> App::OnConfigure(SettingsRegistry&) {
  return Ok();
}

std::span<const CLIAction> App::GetActions() const {
  return {};
}

Result<void> App::OnAction(const CLIActionHit&) {
  return Ok();
}

void App::OnConfigLoaded() {}

void App::OnModules(std::vector<std::string>&) {}

void App::OnRegisterModules(std::vector<IModule*>&) {}

Result<void> App::OnInit() {
  return Ok();
}

void App::OnRun() {
  while (RunFrame()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

void App::OnShutdown() {}

void App::OnStop() {}

void App::OnRelease() {}

void App::ReportError(std::string_view message) {
  REXLOG_ERROR("{}", message);
}

platform::CrashReporterOptions App::GetCrashOptions() {
  return {};
}

rex::ui::IUISystem* App::FindUI() {
  return state_->ui;
}

bool App::IsHeadlessRequested() const {
  return state_->headless;
}

Result<void> App::Fail(std::string_view step, Error error) {
  state_->failed = true;
  state_->DetectHeadless();
  ReportError(std::format("{} failed: {}", step, error.GetDescription()));
  return std::unexpected(std::move(error));
}

bool App::RunFrame() {
  return state_->ui_control->RunFrame(kFrameWaitMs) && !IsShutdownRequested();
}

Result<void> App::Init(const CLIArgList& args) {
#if REX_PLATFORM_IOS
  std::fprintf(stderr, "[ios] App::Init enter (%s)\n", state_->name.c_str());
  std::fflush(stderr);
#endif
  State& state = *state_;
  if (state.stage != State::Stage::kNone) {
    return Fail("Init", Error(ErrorCategory::kRuntime, "App::Init called twice"));
  }
  state.args = args;
  state.stage = State::Stage::kStarted;
  state.phase = AppPhase::kStart;
  detail::ResetAppState();
  detail::InstallSignalHandlers();
  state.signals = true;

  SettingsRegistry& settings = REX_SETTINGS();
  if (auto registered = settings.Register(*this); !registered) {
    return Fail("settings", registered.error());
  }
  state.registered = true;

  rex::Config config;
  config.modules = {"rexfilesystem", "rexhid", "rexapu",  "rexui",
                    "rexgpu",        "rexxam", "rexxbdm", "rexkernel"};
  OnModules(config.modules);
  OnRegisterModules(state.code_modules);
  config.code_modules.push_back(&state.info_module);
  config.code_modules.insert(config.code_modules.end(), state.code_modules.begin(),
                             state.code_modules.end());
  config.select_plugins =
      [this, &state, &settings](
          IInterfaceFactory& factory,
          IInterfaceFactory& private_factory) -> Result<std::vector<std::string>> {
    state.private_host = &private_factory;
    const auto failed = [&](std::string_view step, Error error) {
      state.error_reported = true;
      Result<void> reported = Fail(step, std::move(error));
      return Result<std::vector<std::string>>(std::unexpected(reported.error()));
    };
    state.input = factory.Get<rex::hid::IInputSystem>();
    state.audio = factory.Get<rex::apu::IAudioSystem>();
    state.graphics = factory.Get<rex::gpu::IGraphicsSystem>();
    state.graphics_control = private_factory.Get<gpu::IGraphicsControl>();
    state.ui = factory.Get<rex::ui::IUISystem>();
    state.ui_control = private_factory.Get<ui::IUIControl>();
    if (!state.audio || !state.graphics || !state.graphics_control || !state.ui ||
        !state.ui_control) {
      return failed("systems", Error(ErrorCategory::kModule, "a system module serves no system"));
    }
    if (!state.input && GetRequirements().input) {
      return failed("systems", Error(ErrorCategory::kModule,
                                     "the program needs input and no input module is listed"));
    }
    state.logger = factory.Get<ILogger>();
    if (auto* kernel_control = private_factory.Get<kernel::IKernelControl>()) {
      kernel_control->SetControls(private_factory);
    }
    state.ui_control->SetCloseHandler([] { rex::app::RequestShutdown(0); });
    state.ui_control->SetResizeHandler([graphics = state.graphics_control](u32 width, u32 height) {
      graphics->OnSurfaceResized(width, height);
    });
    state.graphics_control->SetUIPump([ui = state.ui_control](std::chrono::milliseconds timeout) {
      return ui->ServePosts(timeout);
    });
    ISettingsRegistryControl& settings_control = *private_factory.Get<ISettingsRegistryControl>();
    ILoggerControl& logger_control = *private_factory.Get<ILoggerControl>();
    if (auto set = name.SetText(SettingLayer::kTitle, state.name); !set) {
      return failed("name", set.error());
    }
    if (auto set = root.SetText(SettingLayer::kTitle, DefaultRoot(state.name).string()); !set) {
      return failed("root", set.error());
    }
    LogOpenFileLimit();

    if (auto guests = patches::ConfigureGuestVariables(Game().guest_variables); !guests) {
      return failed("guest variables", guests.error());
    }
    if (auto configured = OnConfigure(settings); !configured) {
      return failed("OnConfigure", configured.error());
    }
    const std::span<const CLIAction> actions = GetActions();
    if (auto valid = rex::app::detail::ValidateCLIActions(actions); !valid) {
      return failed("command line action", valid.error());
    }
    std::vector<CLIActionHit> hits;
    if (auto parsed = rex::app::detail::ParseCommandLine(state.args, actions, &hits); !parsed) {
      return failed("command line", parsed.error());
    }
    for (const std::string& positional : state.args.GetPositionals()) {
      state.positionals.push_back(positional);
    }
    for (const CLIActionHit& hit : hits) {
      if (auto handled = OnAction(hit); !handled) {
        return failed("command line action", handled.error());
      }
    }
    if (auto copy = ApplyInstance(settings, state.name); !copy) {
      return failed("copy settings", copy.error());
    }
    if (!single_instance.Get().empty()) {
      auto lock = platform::InstanceLock::Acquire(single_instance.Get());
      if (!lock) {
        return failed("instance lock", lock.error());
      }
      state.lock.emplace(std::move(*lock));
    }
    if (const std::filesystem::path file = REX_PATHS().config_file.Get(); !file.empty()) {
      std::error_code exists;
      if (std::filesystem::exists(file, exists)) {
        if (auto loaded = settings.Load(file, SettingLayer::kFile); !loaded) {
          return failed("config file", loaded.error());
        }
      }
    }
    settings_control.ApplyEnvironment();
    OnConfigLoaded();

    logger_control.ApplySettled();
    if (auto opened = logger_control.OpenFile(log_root.Get(), state.name); !opened) {
      REXLOG_WARN("{}", opened.error().GetDescription());
    }
    State::DrainNotices(settings_control);

    // Split screen (rex/split_screen.h): the launcher's request for N copies ends this start-up at once, and
    // split_screen::Finish starts the copies once the app has shut down. A copy of a running group watches the others.
    if (const std::optional<int> copies = split_screen::StartupRequest(nullptr)) {
      const auto audio = settings.Find(split_screen::kAudioSetting);
      const split_screen::Audio choice = split_screen::ParseAudio(audio ? (*audio)->GetText() : std::string());
      REXLOG_INFO("split screen: the launcher asked for {} copies (audio {})", *copies,
                  split_screen::AudioValue(choice));
      split_screen::SetRequest({*copies, choice});
      ::rex::app::RequestShutdown(0);
    } else {
      split_screen::StartSupervisor({.request_quit = [] { ::rex::app::RequestShutdown(0); }});
    }

    if (IsShutdownRequested()) {
      // The error only unwinds rex::Init. Init reports success to the caller.
      state.ended_early = true;
      return Result<std::vector<std::string>>(
          std::unexpected(Error(ErrorCategory::kRuntime, "startup ended by a shutdown request")));
    }
    if (auto crash = platform::InstallCrashReporter(GetCrashOptions()); !crash) {
      return failed("crash reporter", crash.error());
    }
    state.phase = AppPhase::kProviders;
    state.needs = GetRequirements();
    std::vector<std::string> plugins;
    const auto add_plugins = [&plugins](std::vector<std::string> modules) {
      for (std::string& module : modules) {
        plugins.push_back(std::move(module));
      }
    };
    state.DetectHeadless();
    add_plugins(GetDriverModules(DriverType::kAudio,
                                 ::rex::apu::ResolveAudioDriver(state.audio->GetSettings().driver.Get()), {},
                                 &factory));
    if (state.input) {
      add_plugins(GetDriverModules(DriverType::kInput, state.input->GetSettings().drivers.Get(), {},
                                   &factory));
    }
    add_plugins(
        GetDriverModules(DriverType::kUI, state.ui->GetSettings().driver.Get(), {}, &factory));
    add_plugins(GetDriverModules(DriverType::kGraphics, state.graphics->GetDriverName(),
                                 state.needs.graphics_family, &factory));
    return plugins;
  };

  detail::SetInitOwner(this);
  if (auto started = rex::Init(config); !started) {
    ILogger* const logger = state.logger;
    state.ForgetSystems();
    if (state.ended_early) {
      // Shutdown flushes the log file through this pointer.
      state.logger = logger;
      return Ok();
    }
    if (state.error_reported) {
      return started;
    }
    return Fail("modules", started.error());
  }
  ISettingsRegistryControl& settings_control = *state.private_host->Get<ISettingsRegistryControl>();
  State::DrainNotices(settings_control);
  REXLOG_INFO("{}", settings.EffectiveConfigSummary());
  detail::SetShutdownWake([ui = state.ui_control] { ui->EndFrameLoop(); });

  settings_control.Freeze(SettingLife::kStartupOnly);
  state.phase = AppPhase::kRunning;
  if (auto initialized = OnInit(); !initialized) {
    return Fail("OnInit", initialized.error());
  }
  state.on_init_done = true;
  REX_TRY_VOID(ReportUnknownSettings());
  state.init_done = true;
#if REX_PLATFORM_IOS
  std::fprintf(stderr, "[ios] App::Init OK (%s)\n", state.name.c_str());
  std::fflush(stderr);
#endif
  return Ok();
}

Result<void> App::ReportUnknownSettings() {
  // Every value a source set that reached no setting is listed on one ERROR line (gates fail on it);
  // the command line also fails Init.
  constexpr std::string_view kSource[] = {"Default",     "Title",       "Config", "Environment",
                                          "CommandLine", "Runtime",     "Lock"};
  std::string all;
  std::string hard;
  for (const UnknownSetting& unknown :
       state_->private_host->Get<ISettingsRegistryControl>()->TakeUnknown()) {
    const std::string_view source = kSource[static_cast<size_t>(unknown.layer)];
    all += std::format("{}{} ({})", all.empty() ? "" : ", ", unknown.name, source);
    if (unknown.layer == SettingLayer::kCommandLine) {
      hard += std::format("{}unknown setting '{}' from CommandLine", hard.empty() ? "" : ", ",
                          unknown.name);
    }
  }
  if (!all.empty()) {
    REXLOG_ERROR("settings matched no registered setting: {}", all);
  }
  if (!hard.empty()) {
    return Fail("command line", Error(ErrorCategory::kConfig, std::move(hard)));
  }
  return Ok();
}

void App::Run() {
#if REX_PLATFORM_IOS
  std::fprintf(stderr, "[ios] App::Run enter (init_done=%d)\n", state_->init_done ? 1 : 0);
  std::fflush(stderr);
#endif
  if (state_->init_done) {
    OnRun();
  }
}

rex::hid::IInputSystem& App::GetInput() {
  REX_CHECK(state_->input, "GetInput is valid from OnConfigure, once the modules connect");
  return *state_->input;
}

rex::gpu::IGraphicsSystem& App::GetGraphics() {
  REX_CHECK(state_->graphics, "GetGraphics is valid from OnConfigure, once the modules connect");
  return *state_->graphics;
}

rex::ui::IUISystem& App::GetUI() {
  REX_CHECK(state_->ui, "GetUI is valid from OnConfigure, once the modules connect");
  return *state_->ui;
}

IInterfaceFactory& App::GetControlFactory() {
  REX_CHECK(state_->private_host,
            "GetControlFactory is valid from OnConfigure, once the modules connect");
  return *state_->private_host;
}

rex::apu::IAudioSystem& App::GetAudio() {
  REX_CHECK(state_->audio, "GetAudio is valid from OnConfigure, once the modules connect");
  return *state_->audio;
}

int App::Shutdown() {
#if REX_PLATFORM_IOS
  std::fprintf(stderr, "[ios] App::Shutdown enter\n");
  std::fflush(stderr);
#endif
  State& state = *state_;
  if (state.stage == State::Stage::kShutdown) {
    return state.final_code;
  }
  if (state.stage == State::Stage::kNone) {
    state.stage = State::Stage::kShutdown;
    state.phase = AppPhase::kShutdown;
    state.final_code = state.failed ? 1 : 0;
    return state.final_code;
  }
  state.phase = AppPhase::kShutdown;
  detail::SetShutdownWake({});
  if (state.ui_control) {
    state.ui_control->SetCloseHandler({});
    state.ui_control->SetResizeHandler({});
    state.ui_control->BeginStop();
  }
  OnStop();
  if (state.on_init_done) {
    OnShutdown();
  }
  OnRelease();
  patches::ClearGuestVariables();
  if (state.registered) {
    REX_SETTINGS().Unregister(*this);
    state.registered = false;
  }
  state.lock.reset();
  rex::Stop();
  rex::ResetGame();

  if (auto requested = detail::GetRequestedExitCode()) {
    state.final_code = *requested;
  } else if (state.failed) {
    state.final_code = 1;
  } else {
    state.final_code = 0;
  }
  if (auto restart = detail::TakeRestartArgs(); restart && detail::CanRelaunchProcess()) {
    std::vector<std::string> relaunch_args = *restart;
    if (relaunch_args.empty()) {
      relaunch_args.assign(state.args.GetAll().begin(), state.args.GetAll().end());
    }
    if (auto relaunched = detail::RelaunchProcess(relaunch_args); !relaunched) {
      REXLOG_ERROR("relaunch failed: {}", relaunched.error().GetDescription());
    }
  }
  if (state.logger) {
    state.logger->Flush();
  }
  if (state.signals) {
    detail::RemoveSignalHandlers();
    state.signals = false;
  }
  state.stage = State::Stage::kShutdown;
  detail::FinishTeardown();
  return state.final_code;
}

}  // namespace rex::app
