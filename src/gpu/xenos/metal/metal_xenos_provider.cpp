// SPDX-License-Identifier: BSD-3-Clause
#include <array>
#include <memory>
#include <string>
#include <vector>

#include <rex/setting.h>
#include <rex/settings_registry.h>

#include <rex/driver.h>
#include <rex/driver_module.h>
#include <rex/driver_registration.h>
#include <rex/gpu/graphics_system.h>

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


// The plugin's cvars (metal_*) live in a private table; this exposes each as a string setting
// gpu.metal.<name> so --gpu.metal.x, config files and the manifest's [renderer.settings] reach them.
// The flat old names (metal_x) are aliases.
class MetalSettingsBridge final : public SettingOwner {
 public:
  MetalSettingsBridge() : SettingOwner("gpu.metal") {}
  void Build(ISettingsRegistry& registry) {
    for (rex::cvar::EntryBase* entry : rex::cvar::Entries()) {
      constexpr std::string_view kPrefix = "metal_";
      if (!entry->name.starts_with(kPrefix)) continue;
      const std::string short_name = entry->name.substr(kPrefix.size());
      auto setting = std::make_unique<Setting<std::string>>(this, short_name, std::string(),
                                                            "Metal renderer option " + entry->name);
      auto* raw = setting.get();
      guards_.push_back(raw->OnChange([entry](const std::string& v) {
        if (!v.empty() && entry->SetText(v)) entry->source = rex::cvar::Source::kCommandLine;
      }));
      settings_.push_back(std::move(setting));
      pending_.push_back({entry, raw});
      registry.AddAlias(entry->name, "gpu.metal." + short_name);
    }
  }
  // Values set before this owner registered (title layer, config, command line) are applied now.
  void ApplyCurrent() {
    for (auto& [entry, setting] : pending_) {
      const std::string v = setting->Get();
      if (!v.empty() && entry->SetText(v)) entry->source = rex::cvar::Source::kCommandLine;
    }
  }

 private:
  std::vector<std::unique_ptr<Setting<std::string>>> settings_;
  std::vector<ScopeGuard> guards_;
  std::vector<std::pair<rex::cvar::EntryBase*, Setting<std::string>*>> pending_;
};

class MetalXenosProvider final : public IModule, public IDriverModule {
 public:
  REX_MODULE_SERVES(::rex::IDriverModule)

  std::string_view GetName() const override { return "rexgpu-xenos-metal"; }
  std::span<const InterfaceType> GetRequiredInterfaces() const override { return kRequired; }
  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override {
    rex::memory::SetTagName(rex::gpu::kGPU, "GPU");
    rex::gpu::RegisterXenosCounters();
    if (auto* graphics = factory.Get<rex::gpu::IGraphicsSystem>()) {
      rex::gpu::v10::metal::MetalGraphicsSystem::SetGraphicsSettings(&graphics->GetSettings());
    }
    if (auto* registry = factory.Get<ISettingsRegistry>()) {
      bridge_.Build(*registry);
      if (auto r = registry->Register(bridge_); r) bridge_.ApplyCurrent();
    }
    ApplyLegacyMetalEnv();
    return {};
  }
  void Disconnect() override { rex::gpu::v10::metal::MetalGraphicsSystem::SetGraphicsSettings(nullptr); }
  [[nodiscard]] Result<void> Init() override { return {}; }
  void Shutdown() override {}
  IInterface* QueryInterface(std::string_view name, u32 version) override {
    return FindModuleInterface<IDriverModule>(*this, name, version);
  }
  std::span<const DriverRegistration> GetDrivers() const override { return kDrivers; }

 private:
  MetalSettingsBridge bridge_;
};
}  // namespace rex::gpu::metal

REX_DECLARE_MODULE(rex::gpu::metal::MetalXenosProvider)
