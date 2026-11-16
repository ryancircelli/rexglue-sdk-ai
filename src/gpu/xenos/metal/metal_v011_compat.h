// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <rex/chrono.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>
#include <rex/settings_registry.h>
#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/host/immediate_drawer.h"
#include "gpu/xenos/host/presenter.h"
#include "gpu/xenos/host/surface.h"
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/pipeline/shader/translator.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/primitive_processor.h"
#include "gpu/xenos/sampler_info.h"
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/xenos_graphics_driver_base.h"
#include "gpu/xenos/xenos_settings.h"

namespace rex::graphics {
using namespace rex::gpu;
using GraphicsSystem = rex::gpu::XenosGraphicsDriverBase;
using RegisterFile = rex::xenos::RegisterFile;
using IndexBufferInfo = rex::gpu::CommandProcessor::IndexBufferInfo;
namespace reg = rex::xenos::reg;
}  // namespace rex::graphics

namespace rex::ui {
using namespace rex::gpu;
using UIDrawContext = rex::gpu::OverlayDrawContext;
using ImmediateDrawer = rex::gpu::OverlayDrawer;
using ImmediateTexture = rex::gpu::OverlayTexture;
using ImmediateTextureFilter = rex::gpu::OverlayTextureFilter;
using ImmediateDrawBatch = rex::gpu::OverlayBatch;
using ImmediateDraw = rex::gpu::OverlayDraw;

struct RawImage {
  uint32_t width = 0;
  uint32_t height = 0;
  size_t stride = 0;
  std::vector<uint8_t> data;
};
}  // namespace rex::ui

namespace rex::memory {
class Memory {
 public:
  explicit Memory(IPhysicalMemory& memory) : memory_(memory) {}

  IPhysicalMemory& physical() const { return memory_; }

  template <typename T = uint8_t>
  T TranslatePhysical(uint32_t address) {
    using Value = std::remove_pointer_t<T>;
    if constexpr (std::is_const_v<Value>) {
      return reinterpret_cast<T>(rex::gpu::GetPhysicalToEndForRead<Value>(memory_, address));
    } else {
      auto span = memory_.GetWritablePhysicalSpan(
          {address & rex::gpu::kPhysicalAddressMask,
           rex::gpu::kPhysicalAddressMask + 1 - (address & rex::gpu::kPhysicalAddressMask)});
      return span ? reinterpret_cast<T>(span->data()) : nullptr;
    }
  }

  uint8_t* physical_membase() { return TranslatePhysical<uint8_t*>(0); }

 private:
  IPhysicalMemory& memory_;
};
}  // namespace rex::memory

namespace rex::chrono {
using Clock = rex::Clock;
}

#ifndef REXCVAR_DECLARE
#define REXCVAR_DECLARE(type, name) extern type metal_cvar_##name
#endif
#ifndef REXCVAR_GET
#define REXCVAR_GET(name) metal_cvar_##name
#endif
#ifndef REXCVAR_DEFINE_BOOL
#define REXCVAR_DEFINE_BOOL(name, value, category, description) \
  bool metal_cvar_##name = value
#define REXCVAR_DEFINE_INT32(name, value, category, description) \
  int32_t metal_cvar_##name = value
#define REXCVAR_DEFINE_UINT32(name, value, category, description) \
  uint32_t metal_cvar_##name = value
#define REXCVAR_DEFINE_INT64(name, value, category, description) \
  int64_t metal_cvar_##name = value
#define REXCVAR_DEFINE_UINT64(name, value, category, description) \
  uint64_t metal_cvar_##name = value
#define REXCVAR_DEFINE_DOUBLE(name, value, category, description) \
  double metal_cvar_##name = value
#define REXCVAR_DEFINE_STRING(name, value, category, description) \
  std::string metal_cvar_##name = value
#endif
