// SPDX-License-Identifier: BSD-3-Clause
#include <array>
#include <memory>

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
};
}  // namespace rex::gpu::metal

REX_DECLARE_MODULE(rex::gpu::metal::MetalXenosProvider)
