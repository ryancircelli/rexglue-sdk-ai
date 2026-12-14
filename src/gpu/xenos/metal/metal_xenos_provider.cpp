// SPDX-License-Identifier: BSD-3-Clause
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <memory>
#include <string>
#include <vector>

#include <rex/setting.h>
#include <rex/settings_registry.h>

#include <rex/driver.h>
#include <rex/driver_module.h>
#include <rex/driver_registration.h>
#include <rex/gpu/frame_grab.h>
#include <rex/gpu/graphics_system.h>
#include <rex/graphics/metal_runtime.h>
#include <unistd.h>

#include "gpu/xenos/metal/metal_v011_compat.h"
#include "gpu/xenos/xenos_counters.h"
#include "rex/graphics/metal/metal_graphics_system.h"

namespace rex::gpu::metal {
namespace {
std::unique_ptr<IDriver> CreateDriver() {
  return std::make_unique<rex::gpu::v10::metal::MetalGraphicsSystem>();
}
constexpr std::array<InterfaceType, 1> kRequired = {rex::gpu::IGraphicsSystem::kInterface};
constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kGraphics, "metal", GraphicsFamily::kXenos, &CreateDriver}};
}  // namespace


// The plugin's cvars live in a private table; this exposes each as a string setting
// gpu.metal.<name> (starting at the flag's own value, so the Guide shows it) so --gpu.metal.x, config files and the manifest's [renderer.settings] reach them.
// metal_x is gpu.metal.x; the plugin's other cvars (gpu_allow_invalid_fetch_constants,
// readback_resolve, ...) keep their whole name. The flat old names are aliases unless a core
// setting already owns that name.
class MetalSettingsBridge final : public SettingOwner {
 public:
  MetalSettingsBridge() : SettingOwner("gpu.metal") {}
  void Build(ISettingsRegistry& registry) {
    for (rex::cvar::EntryBase* entry : rex::cvar::Entries()) {
      constexpr std::string_view kPrefix = "metal_";
      const std::string short_name =
          entry->name.starts_with(kPrefix) ? entry->name.substr(kPrefix.size()) : entry->name;
      const std::string full_name = "gpu.metal." + short_name;
      if (registry.Find(full_name)) continue;  // registered twice in the table
      auto setting = std::make_unique<Setting<std::string>>(this, short_name, entry->GetText(),
                                                            "Metal renderer option " + entry->name);
      auto* raw = setting.get();
      guards_.push_back(raw->OnChange([entry](const std::string& v) {
        if (!v.empty() && entry->SetText(v)) entry->source = rex::cvar::Source::kCommandLine;
      }));
      settings_.push_back(std::move(setting));
      pending_.push_back({entry, raw});
      if (!registry.Find(entry->name) && !registry.IsAlias(entry->name)) {
        registry.AddAlias(entry->name, full_name);
      }
    }
  }
  // Values set before this owner registered (title layer, config, command line) are applied now.
  void ApplyCurrent() {
    for (auto& [entry, setting] : pending_) {
      const std::string v = setting->Get();
      if (!v.empty() && v != entry->GetText() && entry->SetText(v)) entry->source = rex::cvar::Source::kCommandLine;
    }
  }

 private:
  std::vector<std::unique_ptr<Setting<std::string>>> settings_;
  std::vector<ScopeGuard> guards_;
  std::vector<std::pair<rex::cvar::EntryBase*, Setting<std::string>*>> pending_;
};

class MetalXenosProvider final : public IModule, public IDriverModule, public IFrameGrab {
 public:
  REX_MODULE_SERVES(::rex::IDriverModule, ::rex::gpu::IFrameGrab)

  std::string_view GetName() const override { return "rexgpu-xenos-metal"; }
  std::span<const InterfaceType> GetRequiredInterfaces() const override { return kRequired; }
  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override {
    rex::memory::SetTagName(rex::gpu::kGPU, "GPU");
    rex::gpu::RegisterXenosCounters();
    if (auto* graphics = factory.Get<rex::gpu::IGraphicsSystem>()) {
      rex::gpu::v10::metal::MetalGraphicsSystem::SetGraphicsSettings(&graphics->GetSettings());
    }
    registry_ = factory.Get<ISettingsRegistry>();
    if (registry_) {
      bridge_ = std::make_unique<MetalSettingsBridge>();
      bridge_->Build(*registry_);
      if (auto r = registry_->Register(*bridge_); r) {
        bridge_registered_ = true;
        bridge_->ApplyCurrent();
      }
    }
    ApplyMetalEnv();
    ArmTraceTrigger();
    return {};
  }
  void Disconnect() override {
    if (registry_ && bridge_ && bridge_registered_) {
      registry_->Unregister(*bridge_);
    }
    bridge_registered_ = false;
    bridge_.reset();
    registry_ = nullptr;
    rex::cvar::ResetAllToDefaults();
    rex::gpu::v10::metal::MetalGraphicsSystem::SetGraphicsSettings(nullptr);
  }
  [[nodiscard]] Result<void> Init() override { return {}; }
  void Shutdown() override {}
  IInterface* QueryInterface(std::string_view name, u32 version) override {
    return FindModuleInterface<IDriverModule, IFrameGrab>(*this, name, version);
  }
  std::span<const DriverRegistration> GetDrivers() const override { return kDrivers; }

  bool GrabGuestFrame(u32& width, u32& height, u32& stride, std::vector<u8>& rgba) override {
    return rex::gpu::v10::metal::CaptureGuestOutputRgba(width, height, stride, rgba);
  }

  std::filesystem::path TraceNextFrame(const std::filesystem::path& into, u32 timeout_ms) override {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (pending_.empty()) return {};
    for (const auto& e : fs::directory_iterator(pending_, ec)) {
      if (e.path().extension() == ".xtr") fs::remove(e.path(), ec);
    }
    std::ofstream(pending_ / "trigger") << "1";
    fs::path found;
    uintmax_t last_size = 0;
    for (u32 waited = 0; waited < timeout_ms && found.empty(); waited += 100) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      for (const auto& f : fs::directory_iterator(pending_, ec)) {
        if (f.path().extension() != ".xtr") continue;
        // The recorder closes the file when the frame ends; a size that stops growing means done.
        const uintmax_t size = fs::file_size(f.path(), ec);
        if (size && size == last_size) found = f.path();
        last_size = size;
      }
    }
    if (found.empty()) {
      fs::remove(pending_ / "trigger", ec);
      return {};
    }
    const fs::path dest = into / found.filename();
    fs::rename(found, dest, ec);
    if (ec) {  // the pending folder is on another volume
      ec.clear();
      fs::copy_file(found, dest, fs::copy_options::overwrite_existing, ec);
      fs::remove(found, ec);
    }
    return ec ? fs::path{} : dest;
  }

 private:
  // Report a Glitch: arm the frame recorder on a per-process trigger file (one stat per frame until
  // it appears). An explicit REX_GPU_TRACE_FRAME/TRIGGER wins and turns TraceNextFrame off.
  void ArmTraceTrigger() {
    if (std::getenv("REX_GPU_TRACE_TRIGGER") || std::getenv("REX_GPU_TRACE_FRAME")) return;
    std::error_code ec;
    // Per process: split screen runs one process per player.
    const auto pending = std::filesystem::temp_directory_path(ec) /
                         ("rex-glitch-pending-" + std::to_string(getpid()));
    std::filesystem::create_directories(pending, ec);
    std::filesystem::remove(pending / "trigger", ec);  // left by a crash, it would record frame 1
    if (ec) return;
    setenv("REX_GPU_TRACE_TRIGGER", (pending / "trigger").c_str(), 0);
    setenv("REX_GPU_TRACE_DIR", pending.c_str(), 0);
    pending_ = pending;
  }

  std::filesystem::path pending_;
  ISettingsRegistry* registry_ = nullptr;
  std::unique_ptr<MetalSettingsBridge> bridge_;
  bool bridge_registered_ = false;
};
}  // namespace rex::gpu::metal

REX_DECLARE_MODULE(rex::gpu::metal::MetalXenosProvider)
