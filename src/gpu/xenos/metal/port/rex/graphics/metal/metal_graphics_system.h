// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>

#include <rex/driver_context.h>
#include <rex/gpu/graphics_system.h>
#include <rex/gpu/xenos_graphics_driver.h>
#include <rex/path_settings.h>
#include <rex/settings_registry.h>

#include "gpu/xenos/host/xenos_presentation.h"
#include "gpu/xenos/xenos_settings.h"
#include "rex/graphics/command_processor.h"
#include "rex/graphics/graphics_system.h"
#include "rex/graphics/register_file.h"

namespace rex::gpu::v10::metal {
class MetalGraphicsSystem final : public IXenosGraphicsDriver,
                                  public XenosSettings,
                                  public PresenterDriver,
                                  public GraphicsSystem {
 public:
  MetalGraphicsSystem();
  ~MetalGraphicsSystem() override;

  static bool IsAvailable();
  static void SetGraphicsSettings(GraphicsSettings* settings);

  std::string_view GetName() const override { return "metal"; }
  [[nodiscard]] Result<void> Initialize(IDriverContext& context) override;
  void Shutdown() override;
  [[nodiscard]] Result<void> SetSurface(const NativeWindow& window) override;
  [[nodiscard]] Result<void> AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                                         IPhysicalWriteWatch& watch,
                                         IGuestInterrupts& interrupts) override;
  void DetachTitle() override;
  FrameStatus WaitForFrame(u32 timeout_ms) override;
  void ResizeSurface(u32 width, u32 height) override;
  [[nodiscard]] bool BeginPresent() override;
  void EndPresent() override;
  void RenderOverlays(ImDrawData& draw_data) override;
  void InitializeRingBuffer(u32 address, u32 size_log2) override;
  void EnableReadPointerWriteBack(u32 address, u32 block_size_log2) override;
  u32 ReadRegister(u32 index) override;
  void WriteRegister(u32 index, u32 value) override;

  bool IsVSyncEnabled() const override;
  const XenosSettings& GetXenosSettings() const override { return *this; }
  GraphicsProvider* provider() const override { return provider_.get(); }
  Presenter* presenter() const override { return GetHostPresenter(); }
  RegisterFile* register_file() override { return &register_file_; }
  void DispatchInterruptCallback(u32 source, u32 cpu) override;

  Presenter* GetHostPresenter() const {
    return presentation_ ? presentation_->GetPresenter() : nullptr;
  }
  CommandProcessor* command_processor() const { return command_processor_.get(); }
  void PrepareForHardExit();
  const TitleInfo& title_info() const { return title_info_; }
  /** The instance with a title attached, for the GPU trace replay host (one per process). */
  static MetalGraphicsSystem* attached() { return attached_.load(std::memory_order_acquire); }

 private:
  void CreateProvider(bool with_presentation);
  std::unique_ptr<CommandProcessor> CreateCommandProcessor();
  void MarkVblank();
  void NotifySwap();

  static inline GraphicsSettings* provided_settings_ = nullptr;
  static inline std::atomic<MetalGraphicsSystem*> attached_{nullptr};
  ISettingsRegistry* settings_ = nullptr;
  GraphicsSettings* graphics_settings_ = nullptr;
  TitleInfo title_info_{};
  IPhysicalMemory* physical_memory_ = nullptr;
  IPhysicalWriteWatch* write_watch_ = nullptr;
  IGuestInterrupts* guest_interrupts_ = nullptr;
  std::unique_ptr<GraphicsProvider> provider_;
  std::unique_ptr<XenosPresentation> presentation_;
  std::unique_ptr<CommandProcessor> command_processor_;
  RegisterFile register_file_;
  std::atomic<bool> vsync_worker_running_{false};
  ScopeGuard vsync_worker_thread_;
  std::mutex frame_mutex_;
  std::condition_variable frame_signal_;
  u64 swap_count_ = 0;
  u64 swap_seen_ = 0;
};
}  // namespace rex::gpu::v10::metal
