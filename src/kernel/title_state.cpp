#include <atomic>
#include <bit>
#include <cstdlib>
#include <format>

#include <rex/chrono.h>
#include <rex/filesystem/mount.h>
#include <rex/filesystem/file_system.h>
#include "gpu/graphics_control.h"
#include <rex/kernel/types/thread.h>
#include <rex/ppc/mmio.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/seh.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/xam/achievement_manager.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/language.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/instance_env.h>
#include <rex/game_info.h>
#include <rex/kernel/game_patches.h>
#include <rex/platform/file.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/kernel_settings.h>
#include <rex/kernel/title_exit.h>
#include <rex/setting.h>
#include <rex/kernel/guest_allocator.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/platform/thread.h>

#include <rex/utility.h>

#include "kernel/title_context.h"
#include "kernel/apu.h"
#include <rex/assert.h>
#include <rex/kernel/object/object.h>
#include <rex/apu/audio_system.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/patch.h>
#include <rex/kernel/savepoint.h>
#if defined(__APPLE__)
#include "kernel/savepoint/savepoint_internal.h"
#endif
#include "base/settings/settings_control.h"
#include "ui/ui_control.h"
#include "kernel/thread_wait.h"
#include "kernel/kernel_init.h"
#include "kernel/shim/heap.h"
#include <rex/title.h>
#include <rex/ui/ui_system.h>
#include <rex/path_settings.h>

#include "kernel/rexkernel_module.h"
#include "kernel/dispatcher.h"
#include "base/core_settings.h"
#include "kernel/title_state.h"
#include "kernel/module_registry.h"
#include "kernel/notification_broadcaster.h"
#include "kernel/object_table.h"
#include "kernel/thread_registry.h"
#include "kernel/settings_access.h"
#include "kernel/categories.h"
#include <rex/kernel/types/content.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include <rex/filesystem/file_system_factory.h>

namespace rex::kernel {

namespace {

rex::Error SetupError(X_STATUS status, std::string message) {
  return {ErrorCategory::kRuntime, std::move(message), static_cast<int>(status)};
}

rex::kernel::XLanguage ResolveUserLanguage(u32 value, rex::ui::IUISystem* ui) {
  if (value == 0) {
    const KernelServices* services = GetKernelServices();
    return ui && services && services->language ? services->language->DetectHostLanguage(*ui)
                                                : rex::kernel::XLanguage::kEnglish;
  }
  const rex::kernel::XLanguage language = rex::kernel::ToXLanguage(value);
  if (language == rex::kernel::XLanguage::kInvalid) {
    REXSYS_WARN("kernel.user_language {} is not a title language, using English", value);
    return rex::kernel::XLanguage::kEnglish;
  }
  return language;
}

std::atomic<TitleRuntime*> g_active{nullptr};

/** The title the kernel module serves, from before XAM attaches to after its subsystems end. */
std::atomic<TitleState*> g_serving{nullptr};
std::atomic<ui::IUIControl*> g_ui_control{nullptr};

}  // namespace

TitleState::TitleState(TitleRuntime& owner, const ppc::PPCImage& image) : owner_(owner) {
  image_ = image;
  has_image_ = true;
}

TitleState::~TitleState() {
  Unload();
}

void TitleState::ResolveRoots() {
  const TitlePaths& paths = GetTitlePaths();
  game_data_root_ = paths.game_root.Get();
  game_flags_ =
      paths.game_writable.Get() ? filesystem::MountFlags::kWritable : filesystem::MountFlags::kNone;
  user_data_root_ = REX_PATHS().user_root.Get();
  update_data_root_ = paths.update_root.Get();
  metadata_root_ = paths.metadata_root.GetLayer() == SettingLayer::kDefault
                       ? std::filesystem::path()
                       : paths.metadata_root.Get();
}

filesystem::IFileSystem* TitleState::GetFileSystem() const {
  return file_system_.get();
}

bool ServeUI(std::chrono::milliseconds timeout) {
  ui::IUIControl* control = g_ui_control.load(std::memory_order_acquire);
  return control && control->ServePosts(timeout);
}

IInterface* TitleState::FindServedInterface(std::string_view name, u32 version) {
  TitleState* state = g_serving.load(std::memory_order_acquire);
  if (!state) {
    return nullptr;
  }
  const auto is = [&](const InterfaceType& type) {
    return type.version == version && name == type.name;
  };
  if (is(IObjectTable::kInterface)) {
    return static_cast<IObjectTable*>(state->object_table_.get());
  }
  if (is(IThreadRegistry::kInterface)) {
    return static_cast<IThreadRegistry*>(state->thread_registry_.get());
  }
  if (is(IModuleRegistry::kInterface)) {
    return static_cast<IModuleRegistry*>(state->module_registry_.get());
  }
  if (is(INotificationBroadcaster::kInterface)) {
    return static_cast<INotificationBroadcaster*>(state->notifier_.get());
  }
  if (is(IOverlappedDispatcher::kInterface)) {
    return static_cast<IOverlappedDispatcher*>(state->dispatcher_.get());
  }
  return nullptr;
}

void TitleState::BeginServing() {
  g_serving.store(this, std::memory_order_release);
}

void TitleState::EndServing() {
  TitleState* self = this;
  g_serving.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
}

TitleRuntime* TitleState::GetActive() {
  return g_active.load(std::memory_order_acquire);
}

std::optional<std::filesystem::path> TitleState::FindMetadataPath(
    const std::filesystem::path& relative_path) const {
  if (!metadata_root_.empty()) {
    std::filesystem::path candidate = metadata_root_ / relative_path;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
    return std::nullopt;
  }

  const std::filesystem::path candidates[] = {
      game_data_root_ / "metadata" / relative_path,
      game_data_root_.parent_path() / "metadata" / relative_path,
      game_data_root_ / relative_path,
  };
  for (const auto& candidate : candidates) {
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
  }
  return std::nullopt;
}

Result<void> TitleState::LoadKernel() {
  if (GetActive() != nullptr) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "another runtime is active"));
  }
  const KernelServices* services = GetKernelServices();
  if (!services) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the kernel module is not running"));
  }
  if (!services->xam || !services->managers) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                          "the rexxam module is not loaded, a title cannot launch without it"));
  }
  ResolveRoots();

  auto fail = [this](X_STATUS status, std::string_view reason) -> Result<void> {
    Shutdown();
    return Err(SetupError(status, std::string(reason)));
  };

  rex::InitializeSEH();

  Clock::SetGuestTickFrequency(50000000);
  // Deterministic benchmark: the same date every run, so a game seeding its RNG from it gets one seed.
  Clock::SetGuestSystemTimeBase(GetClockSettings().frame_lock_hz.Get() > 0.0
                                    ? 134116992000000000ull  // 2026-01-01 as a FILETIME
                                    : Clock::QueryHostSystemTime());
  Clock::SetGuestTimeScalar(GetClockSettings().guest_time_scale.Get());

  if (const auto& lib = rex::kernel::GetRuntimeSettings().patch_library.Get(); !lib.empty()) {
    auto r = patch::LoadPatchLibrary(lib);
    if (r.ok) {
      REXSYS_INFO("[patch-reload] version {} ok: {} patched, {} unmatched", r.version, r.applied,
                  r.unmatched.size());
    } else {
      REXSYS_ERROR("[patch-reload] load failed, keeping original code: {}", r.error);
    }
    if (rex::kernel::GetRuntimeSettings().patch_reload.Get()) patch::StartPatchWatcher(lib);
  }

  platform::WidenProcessAffinity();

  ui_ = nullptr;
  user_language_ = ResolveUserLanguage(GetKernelSettings().user_language.Get(), ui_);

  memory_ = std::make_unique<kernel::GuestAddressSpace>();
  if (!memory_->Initialize(image_.codegen_flags.no_phys_alias)) {
    return fail(X_STATUS_UNSUCCESSFUL, "memory init failed");
  }
  memory_->SetBudget(rex::kernel::GetRuntimeSettings().title_memory_mb.Get());
  guest_memory_ = new GuestMemory(*memory_);

  function_dispatcher_ = std::make_unique<kernel::FunctionDispatcher>(memory_.get());

  file_system_ = services->file_system->Create();

  if (auto created = CreateSubsystems(); !created) {
    return fail(X_STATUS_UNSUCCESSFUL, created.error().message);
  }

  if (auto initialized = kernel::InitializeKernel(owner_); !initialized) {
    return fail(X_STATUS_UNSUCCESSFUL, initialized.error().message);
  }

  if (game_data_root_.empty()) {
    REXSYS_WARN("TitleRuntime::Load: no game_data_root, the standard mounts are skipped");
  } else {
    if (auto mounted =
            file_system_->ConfigureStandardMounts(game_data_root_, update_data_root_, game_flags_);
        !mounted) {
      return fail(X_STATUS_UNSUCCESSFUL, mounted.error().message);
    }
    if (!user_data_root_.empty()) {
#if defined(__APPLE__)
      savepoint::RecoverInterruptedCacheRestore(user_data_root_);
#endif
      // Named cache files must retain their bytes: replay and streaming users reopen and seek
      // these files. A raw partition sink cannot serve them.
      constexpr std::string_view kCacheMount = "\\Device\\Harddisk0\\PartitionCache";
      const auto cache_root = std::filesystem::absolute(user_data_root_) / "cache" / "files";
      std::error_code ec;
      std::filesystem::create_directories(cache_root, ec);
      auto cache = file_system_->Mount({std::string(kCacheMount), filesystem::ProviderType::kHostDirectory,
                                        cache_root, filesystem::MountFlags::kWritable, {}});
      if (!cache) {
        return fail(X_STATUS_UNSUCCESSFUL, cache.error().message);
      }
      if (auto linked = file_system_->Link("cache:", kCacheMount); !linked) {
        return fail(X_STATUS_UNSUCCESSFUL, linked.error().message);
      }
      // Halo 3 opens named files on the drive-letter cache volumes cache0: / cache1:.
      for (const std::string_view name : {"cache0", "cache1"}) {
        const std::string mount = std::format("\\Device\\Harddisk0\\Partition{}", name);
        const auto root = std::filesystem::absolute(user_data_root_) / "cache" / name;
        std::filesystem::create_directories(root, ec);
        auto volume = file_system_->Mount(
            {mount, filesystem::ProviderType::kHostDirectory, root, filesystem::MountFlags::kWritable, {}});
        if (!volume || !file_system_->Link(std::format("{}:", name), mount)) {
          REXSYS_WARN("TitleRuntime::Load: could not mount {}:", name);
        }
      }
    }
  }

  setup_complete_ = true;
  g_active.store(&owner_, std::memory_order_release);
  if (tool_mode_) {
    REXSYS_DEBUG("Runtime initialized in tool mode (no GPU)");
  }
  return Ok();
}

Result<void> TitleState::AttachSystems(gpu::IGraphicsControl* graphics, rex::ui::IUISystem* ui,
                                       ui::IUIControl* ui_control, rex::hid::IInputSystem* input,
                                       rex::apu::IAudioSystem* audio, const VideoMode& video_mode) {
  if (!setup_complete_ || attached_) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the runtime is not loaded or is attached"));
  }
  auto fail = [this](X_STATUS status, std::string_view reason) -> Result<void> {
    Shutdown();
    return Err(SetupError(status, std::string(reason)));
  };

  video_mode_ = video_mode;
  ui_ = ui;
  ui_control_ = ui_control;
  if (ui_control_) {
    g_ui_control.store(ui_control_, std::memory_order_release);
  }
  user_language_ = ResolveUserLanguage(GetKernelSettings().user_language.Get(), ui_);

  xam_->SetTitleLanguage(user_language_);
  xam_->AttachSystems(ui_, input, video_mode_);

  if (!audio) {
    REXAPU_INFO("no audio system is attached, the title gets no audio clients");
  }
  apu_ = std::make_unique<kernel::APU>(owner_, audio);
  if (auto started = apu_->Setup(); !started) {
    REXAPU_WARN("the APU failed to start, audio is disabled, {}", started.error().message);
    apu_.reset();
  }

  title_context_ = std::make_unique<TitleContext>(owner_);
  graphics_ = graphics;
  if (graphics_) {
    if (auto status = graphics_->AttachTitle(GetTitleInfo(), *title_context_, *title_context_,
                                             *title_context_);
        !status) {
      graphics_ = nullptr;
      return fail(X_STATUS_UNSUCCESSFUL,
                  std::format("graphics attach failed, {}", status.error().message));
    }
    graphics_attached_ = true;
    rex::ppc::AttachMMIO(rex::ppc::MMIOBlock::kGPU, {this, GraphicsReadThunk, GraphicsWriteThunk});
  }
  REXSYS_DEBUG("GPU initialized");

  attached_ = true;
  REXSYS_DEBUG("Runtime initialized successfully");
  return Ok();
}

std::optional<ppc::PPCCallUsage> TitleState::GetCallUsage(PPCFunc* host) const {
  if (func_mappings_ == nullptr || call_usage_ == nullptr || host == nullptr) {
    return std::nullopt;
  }
  for (const PPCFuncMapping* mapping = func_mappings_; mapping->address != 0; ++mapping) {
    if (mapping->host != host) {
      continue;
    }
    for (const ppc::PPCCallUsage* usage = call_usage_; usage->address != 0; ++usage) {
      if (usage->address == mapping->address) {
        return *usage;
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

Result<void> TitleState::InstallImage() {
  const rex::ppc::PPCImage& image_info = image_;

  codegen_flags_ = image_info.codegen_flags;
  func_mappings_ = image_info.func_mappings;
  call_usage_ = image_info.call_usage;
  if (image_info.recompiled_code) {
    function_dispatcher_->AddRecompiledCode(image_info.recompiled_code());
  }

  if (!function_dispatcher_->InitializeFunctionTable(image_info.code_base, image_info.code_size,
                                                     image_info.image_base, image_info.image_size,
                                                     /*is_entrypoint=*/true)) {
    Shutdown();
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the function table cannot be initialized"));
  }

  if (image_info.func_mappings) {
    int count = 0;
    int duplicates = 0;
    int rejected = 0;
    for (int i = 0; image_info.func_mappings[i].address != 0; ++i) {
      u32 address = static_cast<u32>(image_info.func_mappings[i].address);
      auto* host = image_info.func_mappings[i].host;
      if (!host) {
        continue;
      }
      if (function_dispatcher_->GetFunction(address)) {
        REXSYS_WARN("func_mappings: duplicate guest address {:08X}", address);
        ++duplicates;
      }
      if (!function_dispatcher_->SetFunction(address, host)) {
        ++rejected;
      } else {
        ++count;
      }
    }
    REXSYS_DEBUG("Registered {} recompiled functions ({} duplicates, {} rejected)", count,
                 duplicates, rejected);
    if (rejected > 0) {
      Shutdown();
      return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                            std::format("{} func_mappings entries were rejected", rejected)));
    }
  }

  REXSYS_DEBUG("Runtime setup complete (code {:08X} to {:08X}, image {:08X} to {:08X})",
               image_info.code_base, image_info.code_base + image_info.code_size,
               image_info.image_base, image_info.image_base + image_info.image_size);

  const auto& flags = image_info.codegen_flags;
  REXSYS_DEBUG(
      "Codegen config skip_lr={} skip_msr={} ctr={} xer={} cr={} reserved={} "
      "non_argument={} non_volatile={} no_phys_alias={} fpcr_sticky_ftz={}",
      flags.skip_lr, flags.skip_msr, flags.ctr_as_local, flags.xer_as_local, flags.cr_as_local,
      flags.reserved_as_local, flags.non_argument_as_local, flags.non_volatile_as_local,
      flags.no_phys_alias, flags.fpcr_sticky_ftz);

  return Ok();
}

u32 TitleState::GraphicsReadThunk(void* context, u32 address) {
  return static_cast<TitleState*>(context)->graphics_->ReadRegister((address & 0xFFFF) / 4);
}

void TitleState::GraphicsWriteThunk(void* context, u32 address, u32 value) {
  static_cast<TitleState*>(context)->graphics_->WriteRegister((address & 0xFFFF) / 4, value);
}

void TitleState::InitializeGPURingBuffer(u32 address, u32 size_log2) {
  if (graphics_) {
    graphics_->InitializeRingBuffer(address, size_log2);
  }
}

void TitleState::EnableGPUReadPointerWriteBack(u32 address, u32 block_size_log2) {
  if (graphics_) {
    graphics_->EnableReadPointerWriteBack(address, block_size_log2);
  }
}

void TitleState::DetachSystems() {
  if (graphics_attached_) {
    rex::ppc::DetachMMIO(rex::ppc::MMIOBlock::kGPU, this);
    graphics_->DetachTitle();
    graphics_attached_ = false;
  }
  graphics_ = nullptr;
  if (ui_control_) {
    ui::IUIControl* control = ui_control_;
    g_ui_control.compare_exchange_strong(control, nullptr, std::memory_order_acq_rel);
    ui_control_ = nullptr;
  }
  title_context_.reset();
  if (apu_) {
    apu_->Shutdown();
    apu_.reset();
  }
  if (xam_) {
    xam_->DetachSystems();
  }
  attached_ = false;
}

void TitleState::Shutdown() {
  title_launched_.store(false, std::memory_order_release);
  if (settings_control_) {
    settings_control_->Thaw(SettingLife::kUntilLaunch);
    settings_control_ = nullptr;
  }
  TitleRuntime* self = &owner_;
  g_active.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  if (!setup_complete_ && !memory_) {
    return;
  }
  StopThreads();
  DetachSystems();
  patches::OnTitleUnloaded();
  DestroySubsystems();
  EndServing();
  function_dispatcher_.reset();
  if (file_system_) {
    file_system_->Clear();
    file_system_.reset();
  }
  delete guest_memory_;
  guest_memory_ = nullptr;
  heap.Shutdown();
  fiber_count = 0;
  audio_submit_logs = 0;
  memory_.reset();
  setup_complete_ = false;
  terminating_title_.store(false, std::memory_order_release);
  terminate_claimed_.store(false, std::memory_order_release);
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = nullptr;
    title_exit_reported_ = false;
  }
}

void TitleState::SetAudioPaused(bool paused) {
  if (apu_) {
    apu_->SetPaused(paused);
  }
}

bool TitleState::IsAudioPaused() const {
  return apu_ && apu_->IsPaused();
}

Result<void> TitleState::LoadXEXImage(const std::string_view module_path) {
  REXSYS_DEBUG("Loading XEX image {}", std::string(module_path));

  const X_HANDLE handle = kernel::ModuleObject::CreateUserModule(owner_);
  if (!handle) {
    return Err(SetupError(X_STATUS_NO_MEMORY, "no module object for the image"));
  }
  auto module = object_table_->Get<kernel::ModuleObject>(handle);
  X_STATUS status = module->LoadFromFile(owner_, module_path);
  if (XFAILED(status)) {
    kernel::CloseOwned(*object_table_, handle);
    return Err(
        SetupError(status, std::format("cannot load {}, status {:08X}", module_path, status)));
  }

  // Code generated from another executable or title update would run against the wrong data silently.
  if (const auto* xex = module->GetXEX(); xex && !tool_mode_ && image_.image_size &&
      (xex->GetBaseAddress() != image_.image_base || xex->GetImageSize() != image_.image_size)) {
    auto message = std::format(
        "the game executable {} does not match this build (loaded image {:08X}+{:X}, built for "
        "{:08X}+{:X}); check the game files and the title update",
        module_path, xex->GetBaseAddress(), xex->GetImageSize(), image_.image_base, image_.image_size);
    REXSYS_ERROR("{}", message);
    kernel::CloseOwned(*object_table_, handle);
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, std::move(message)));
  }

  SetExecutableModule(handle);
  REXSYS_DEBUG("  XEX image loaded successfully");
  return Ok();
}

X_HANDLE TitleState::PrepareModuleLaunch() {
  const std::optional<X_HANDLE> executable = module_registry_->GetExecutable();
  if (!executable) {
    REXSYS_FAIL(0, "TitleRuntime::PrepareModuleLaunch: No executable module loaded");
  }
  auto module = object_table_->Get<kernel::ModuleObject>(*executable);
  if (!module || !module->processor_module->IsExecutable()) {
    REXSYS_FAIL(0, "TitleRuntime::PrepareModuleLaunch: Failed to prepare module");
  }
  SetExecutableModule(*executable);
  REXSYS_DEBUG("Runtime: Preparing module launch...");
  auto thread = std::make_unique<kernel::KernelThread>(owner_, module->user.stack_size, 0,
                                                       module->user.entry_point, 0,
                                                       kernel::kXCreateSuspended, true, true);
  thread->SetName("Main XThread");
  Result<X_HANDLE> launched = thread_registry_->Launch(std::move(thread));
  if (!launched) {
    REXSYS_FAIL(0, "Could not create launch thread, {:08X}", kernel::ToXStatus(launched));
  }
  if (auto launch_thread = thread_registry_->FindByHandle(*launched)) {
    REXSYS_DEBUG("  Module prepared on thread '{}'", launch_thread->GetName());
  }
  return *launched;
}

IObjectTable& TitleState::GetObjectTable() {
  return *object_table_;
}

IThreadRegistry& TitleState::GetThreadRegistry() {
  return *thread_registry_;
}

Result<u32> TitleState::WorkspaceProxy::Allocate(u32 size, bool zero) {
  return owner_.workspace_->Allocate(size, zero);
}

void TitleState::WorkspaceProxy::Free(u32 address) {
  owner_.workspace_->Free(address);
}

WorkspaceHeap& TitleState::GetWorkspace() {
  return *workspace_;
}

IModuleRegistry& TitleState::GetModuleRegistry() {
  return *module_registry_;
}

INotificationBroadcaster& TitleState::GetNotificationBroadcaster() {
  return *notifier_;
}

rex::xam::IContentManager& TitleState::GetContentManager() {
  return xam_managers_->GetContentManager();
}

rex::xam::IAchievementManager& TitleState::GetAchievementManager() {
  return xam_managers_->GetAchievementManager();
}

IOverlappedDispatcher& TitleState::GetOverlappedDispatcher() {
  return *dispatcher_;
}

IDPCQueue& TitleState::GetDPCQueue() {
  return *dispatcher_;
}

rex::ScopeGuard TitleState::OnTitleExit(rex::MoveOnlyFunction<void(TitleExitReason)> callback) {
  u64 serial = 0;
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = std::move(callback);
    serial = ++title_exit_serial_;
  }
  return rex::ScopeGuard([this, serial] {
    std::lock_guard lock(title_exit_mutex_);
    if (title_exit_serial_ == serial) {
      title_exit_callback_ = nullptr;
    }
  });
}

KernelSettings& TitleState::GetKernelSettings() const {
  const KernelServices* services = GetKernelServices();
  REXSYS_CHECK(services, "the kernel settings exist while the kernel module is connected");
  return *services->kernel_settings;
}

void TitleState::ReportTitleLaunched() {
  if (!settings_control_) {
    const KernelServices* services = GetKernelServices();
    if (services && services->controls) {
      settings_control_ = services->controls->Get<ISettingsRegistryControl>();
      if (settings_control_) {
        settings_control_->Freeze(SettingLife::kUntilLaunch);
      }
    }
  }
  title_launched_.store(true, std::memory_order_release);
}

bool TitleState::IsTitleLaunched() const {
  return title_launched_.load(std::memory_order_acquire);
}

void TitleState::ReportTitleExit(TitleExitReason reason) {
  std::lock_guard lock(title_exit_mutex_);
  if (title_exit_reported_) {
    return;
  }
  title_exit_reported_ = true;
  title_launched_.store(false, std::memory_order_release);
  if (title_exit_callback_) {
    title_exit_callback_(reason);
  }
}

Result<void> TitleState::Load() {
  if (!has_image_) {
    return Err(ErrorCategory::kRuntime, "the runtime was not built from an image");
  }
  if (setup_complete_) {
    return Err(ErrorCategory::kRuntime, "the title is already loaded");
  }
  auto fail = [this](std::string message) -> Result<void> {
    Shutdown();
    return Err(ErrorCategory::kRuntime, std::move(message));
  };

  tool_mode_ = image_.code_size == 0;
  // Game patch files: packs bundled with the app, the player's folder, and patches_dir.
  if (const auto& rs = GetRuntimeSettings(); !tool_mode_ && rs.apply_patches.Get()) {
    // Read the setting here: ResolveRoots (LoadKernel) has not filled user_data_root_ yet.
    // Copies (Split Screen) share the player's patch files and on/off choices from the main folder.
    const auto user_patches = rex::SharedFolder(std::filesystem::absolute(REX_PATHS().user_root.Get())) / "patches";
    std::vector<std::filesystem::path> dirs{
        rex::platform::GetExecutableFolder() / ".." / "Resources" / "patches", user_patches};
    if (!rs.patches_dir.Get().empty()) dirs.emplace_back(rs.patches_dir.Get());
    patches::Configure(std::move(dirs), user_patches / "enabled");
  }
  if (auto loaded = LoadKernel(); !loaded) {
    return fail(std::format("runtime load failed, {}", loaded.error().message));
  }
  if (!tool_mode_) {
    if (auto installed = InstallImage(); !installed) {
      return fail(std::format("runtime load failed, {}", installed.error().message));
    }
  }
  if (image_.register_modules) {
    image_.register_modules(GetModuleRegistry());
  }
  const TitlePaths& paths = GetTitlePaths();
  const std::string imports = paths.imports.Get();
  for (size_t start = 0; start < imports.size();) {
    const size_t end = imports.find('|', start);
    const std::string_view candidate =
        std::string_view(imports).substr(start, end == std::string::npos ? end : end - start);
    if (!candidate.empty()) {
      GetModuleRegistry().AddImportCandidate(std::format("game:\\{}", candidate));
    }
    start = end == std::string::npos ? imports.size() : end + 1;
  }
  if (const std::string entry = paths.entry.Get(); !entry.empty()) {
    const std::string image = std::format("game:\\{}", entry);
    if (!GetFileSystem()->Stat(image)) {
      return fail(std::format("Entrypoint XEX {} was not found", image));
    }
    if (auto loaded = LoadXEXImage(image); !loaded) {
      return fail(std::format("Failed to load XEX ({}), {}", image, loaded.error().message));
    }
  }
  if (image_.shim_heap &&
      !kernel::shim::InitHeap(rex::kernel::GetRuntimeSettings().heap_size_mb.Get(),
                              GetAddressSpace())) {
    return fail("shim heap initialization failed");
  }
  return Ok();
}

Result<void> TitleState::Launch() {
  if (!IsLoaded() || running_) {
    return Err(ErrorCategory::kRuntime, "the title is not loaded or is running");
  }
  const KernelServices* services = GetKernelServices();
  if (!services || !services->controls) {
    return Err(ErrorCategory::kRuntime, "the kernel was given no controls");
  }
  IInterfaceFactory& controls = *services->controls;
  rex::ui::IUISystem* ui = controls.Get<rex::ui::IUISystem>();
  ui::IUIControl* ui_control = controls.Get<ui::IUIControl>();
  if (!ui || !ui_control) {
    return Err(ErrorCategory::kRuntime, "the app serves no UI system");
  }
  if (!controls.Get<ISettingsRegistryControl>()) {
    return Err(ErrorCategory::kRuntime, "the app serves no settings control");
  }
  rex::hid::IInputSystem* input = controls.Get<rex::hid::IInputSystem>();
  rex::apu::IAudioSystem* audio = controls.Get<rex::apu::IAudioSystem>();
  if (auto attached = AttachSystems(controls.Get<gpu::IGraphicsControl>(), ui, ui_control, input,
                                    audio, ui->GetVideoMode());
      !attached) {
    Unload();
    return Err(ErrorCategory::kRuntime,
               std::format("runtime attach failed, {}", attached.error().message));
  }
  attached_ui_ = ui;
  if (auto attached = ui_control->AttachTitle(GetTitleInfo(), *title_context_); !attached) {
    attached_ui_ = nullptr;
    Unload();
    return attached;
  }

  const X_HANDLE main_thread = PrepareModuleLaunch();
  if (!main_thread) {
    Unload();
    return Err(ErrorCategory::kRuntime, "the title's main thread could not be created");
  }
  ReportTitleLaunched();
  running_ = true;

  // `start` may be kept by the launch hold and called later from any thread. It hands the thread
  // to the UI thread once; Unload, which also runs there, cancels a start that has not run yet.
  auto held = std::make_shared<HeldLaunch>();
  held->main_thread = main_thread;
  held_launch_ = held;
  auto start = [this, ui, held]() {
    if (held->started.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    ui->PostTask([this, held] {
      if (held->cancelled.load(std::memory_order_acquire)) {
        return;
      }
      StartMainThread(held->main_thread);
    });
  };
  if (launch_hold_ && launch_hold_(start)) {
    REXSYS_INFO("Main guest thread held by the app until it is released");
  } else if (!held->started.exchange(true, std::memory_order_acq_rel)) {
    StartMainThread(main_thread);
  }
  return Ok();
}

void TitleState::SetLaunchHold(rex::MoveOnlyFunction<bool(std::function<void()> start)> hold) {
  launch_hold_ = std::move(hold);
}

void TitleState::StartMainThread(X_HANDLE main_thread) {
  std::string savepoint_file = GetKernelSettings().load_savepoint.Get();
  if (const char* env = std::getenv("REX_LOAD_SAVEPOINT"); env && *env) {
    savepoint_file = env;
  }
  if (savepoint_file.empty()) {
    GetThreadRegistry().FindByHandle(main_thread)->Resume();
  } else if (!savepoint::LoadAtLaunch(savepoint_file)) {
    // A launch asked to continue a save point must not quietly start the title from the beginning.
    REXSYS_ERROR("Save point {} did not load; the title ends", savepoint_file);
    ReportTitleExit(TitleExitReason::kTitleDataError);
    return;
  }
  if (!savepoint_file.empty()) {
    // States are saved with the Guide open, so the title last read XN_SYS_UI = 1; this process never opened the
    // Guide, so closing it sends nothing and the title would stay paused.
    notifier_->BroadcastNotification(0x9, 0);
  }
  monitor_ = platform::Spawn("Title Monitor", [this](const std::stop_token&) {
    std::unique_lock rewind_lock(guest_rewind_mutex_);
    auto main = thread_registry_->FindMainGuestThread();
    while (main) {
      rewind_lock.unlock();
      rex::platform::Wait(main->GetThread(), false, std::chrono::milliseconds::max());
      rewind_lock.lock();
      auto current = thread_registry_->FindMainGuestThread();
      if (current.GetThread() == main.GetThread()) {
        kernel::CloseOwned(GetObjectTable(), main->GetHandle());
        break;
      }
      main = std::move(current);
    }
    title_launched_.store(false, std::memory_order_release);
    rewind_lock.unlock();
    ReportTitleExit(TitleExitReason::kNormalExit);
  });
}

void TitleState::Unload() {
  if (!setup_complete_ && !memory_) {
    return;
  }
  REX_ASSERT(!attached_ui_ || attached_ui_->IsUIThread(), "Unload runs on the UI thread");
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = nullptr;
  }
  ui::IUIControl* const ui_control = ui_control_;
  if (ui_control) {
    ui_control->SetTitleStopping(true);
  }
  const ScopeGuard title_stopped([ui_control] {
    if (ui_control) {
      ui_control->SetTitleStopping(false);
    }
  });
  if (attached_ui_) {
    ui_control_->DetachTitle();
    attached_ui_ = nullptr;
  }
  if (held_launch_) {
    held_launch_->cancelled.store(true, std::memory_order_release);
    if (!held_launch_->started.exchange(true, std::memory_order_acq_rel)) {
      // Never started: the creation reference is still ours.
      kernel::CloseOwned(GetObjectTable(), held_launch_->main_thread);
    }
    held_launch_.reset();
  }
  if (running_ && setup_complete_) {
    TerminateTitle();
  }
  monitor_ = {};
  running_ = false;
  Shutdown();
}

bool TitleState::IsLoaded() const {
  return setup_complete_;
}

bool TitleState::IsRunning() const {
  return running_;
}

TitleInfo TitleState::GetTitleInfo() {
  TitleInfo info;
  info.video_mode = video_mode_;
  if (GetModuleRegistry().GetExecutable()) {
    info.title_id = xam_managers_->GetTitleID();
  }
  return info;
}

u32 TitleState::GetTitleID() const {
  return setup_complete_ ? xam_managers_->GetTitleID() : 0;
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> TitleState::GetTitleXDBF() const {
  return xam_managers_->GetTitleXDBF();
}

void TitleState::LoadAchievements() {
  std::vector<Achievement> achievements;

  const std::unique_ptr<rex::filesystem::IXDBFTitleData> db = xam_managers_->GetTitleXDBF();
  if (db->IsValid()) {
    const rex::kernel::XLanguage language = db->GetSupportedLanguage(user_language_);
    for (const auto& entry : db->GetAchievements()) {
      Achievement info;
      info.id = entry.id;
      info.label = db->GetStringTableEntry(language, entry.label_id);
      info.description = db->GetStringTableEntry(language, entry.description_id);
      info.unachieved_description = db->GetStringTableEntry(language, entry.unachieved_id);
      info.image_id = entry.image_id;
      info.gamerscore = entry.gamerscore;
      info.flags = entry.flags;
      achievements.push_back(std::move(info));
    }
  }

  xam_managers_->GetAchievementManager().ReplaceAchievements(std::move(achievements));
  if (auto metadata_path = FindMetadataPath("achievements.toml")) {
    if (auto loaded = xam_managers_->GetAchievementManager().LoadMetadataFile(*metadata_path);
        !loaded) {
      REXSYS_WARN("achievements metadata {} ignored, {}", rex::string::PathToUTF8(*metadata_path),
                  loaded.error().message);
    }
  }

  const auto user_root = user_data_root_;
  if (!user_root.empty()) {
    xam_managers_->GetAchievementManager().LoadUnlockStateFrom(user_root,
                                                               xam_managers_->GetTitleID());
  }
}

Result<void> TitleState::CreateXAM() {
  std::filesystem::path user_data_root = user_data_root_;
  if (!user_data_root.empty()) {
    user_data_root = std::filesystem::absolute(user_data_root);
  }
  xam_ = GetKernelServices()->xam;
  xam_managers_ = GetKernelServices()->managers;
  if (auto attached = xam_->AttachTitle(rex::xam::XAMKernelInterfaces{
          .exit = *this,
          .debug = *this,
          .heap = *memory_,
          .workspace = workspace_proxy_,
          .file_system = *file_system_,
          .file_system_factory = *GetKernelServices()->file_system,
          .membase = memory_->GetMembase(),
          .user_data_root = std::move(user_data_root),
      });
      !attached) {
    return attached;
  }
  xam_->SetTitleLanguage(user_language_);
  return {};
}

void TitleState::WriteTitleDebugString(std::string_view text) {
  REXTITLE_DEV("{}", text);
}

void TitleState::ReleaseXAMApps() {
  if (xam_) {
    xam_->DestroyApps();
  }
}

void TitleState::DestroyXAM() {
  if (xam_) {
    xam_->DetachTitle();
    xam_ = nullptr;
    xam_managers_ = nullptr;
  }
}

}  // namespace rex::kernel
