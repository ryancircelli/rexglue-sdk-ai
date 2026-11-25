// SPDX-License-Identifier: BSD-3-Clause
#pragma once
namespace rex::gpu { class Presenter; }
namespace rex::gpu::v10::metal {
// Disabled unless REX_METAL_TEST_CONTROL_DIR is set.
void StartMetalTestControl(Presenter* presenter);
}
