// SPDX-License-Identifier: BSD-3-Clause
#pragma once

namespace rex::gpu::v10::metal {

// Runs on the command processor at its safe point before guest RAM is captured.
template <typename CommandProcessor>
bool PrepareSavepointCapture(CommandProcessor& cp) {
  if (!cp.DrainForCheckpoint()) {
    return false;
  }
  return cp.SyncGpuOutputToGuest(false);
}

}  // namespace rex::gpu::v10::metal
