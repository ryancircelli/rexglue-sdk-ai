// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/host/presenter.h"

namespace rex::gpu::v10 {
class RegisterFile;

class GraphicsSystem {
 public:
  virtual ~GraphicsSystem() = default;
  virtual GraphicsProvider* provider() const = 0;
  virtual Presenter* presenter() const = 0;
  virtual RegisterFile* register_file() = 0;
  virtual void DispatchInterruptCallback(uint32_t source, uint32_t cpu) = 0;
};
}  // namespace rex::gpu
