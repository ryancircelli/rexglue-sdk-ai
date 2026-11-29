// SPDX-License-Identifier: BSD-3-Clause
#include <atomic>
#include <cstdlib>

#include <rex/bench.h>
#include <rex/graphics/metal_runtime.h>
#include <rex/graphics/swap_hook.h>
#include <rex/kernel/game_patches.h>
#include <rex/kernel/patch.h>
#include <rex/logging/log_category.h>
#include "metal_flags.h"

REXCVAR_DECLARE(bool, metal_type0_register_batching);
REXCVAR_DECLARE(bool, metal_reg_early_out);
REXCVAR_DECLARE(bool, metal_bindless_cache);
REXCVAR_DECLARE(bool, metal_draw_consts_dirty);
namespace rex::gpu::v10 {
namespace {
std::atomic<SwapHook> g_hook{nullptr};
std::atomic<GpuJobHook> g_job_hook{nullptr};
std::atomic<GuestWriteHook> g_guest_write_hook{nullptr};
}

void SetSwapHook(SwapHook hook) { g_hook.store(hook, std::memory_order_release); }
PerfStats& GetPerfStats() {
  static PerfStats stats;
  return stats;
}
void SetGpuJobHook(GpuJobHook hook) { g_job_hook.store(hook, std::memory_order_release); }
void NotifyGpuJob(uint64_t order, uint64_t ns, bool measured) {
  if (measured) rex::bench::AddGpuNs(ns);
  if (GpuJobHook hook = g_job_hook.load(std::memory_order_acquire)) hook(order, ns, measured);
}
void NotifySwap(uint32_t width, uint32_t height) {
  rex::bench::OnFrame();  // frame-locked guest clock step + deterministic bench window
  // Frame boundary: bind a freshly prepared patch library (no-op unless one is pending).
  if (rex::patch::CommitPendingPatch()) {
    REXSYS_INFO("[patch-reload] version {} ok", rex::patch::CommittedPatchVersion());
  }
  rex::patches::HoldEnabled();
  if (SwapHook hook = g_hook.load(std::memory_order_acquire)) hook(width, height);
}
void SetGuestWriteHook(GuestWriteHook hook) {
  g_guest_write_hook.store(hook, std::memory_order_release);
}
void NotifyGuestWrite() {
  if (GuestWriteHook hook = g_guest_write_hook.load(std::memory_order_acquire)) hook();
}
}  // namespace rex::gpu

namespace rex::gpu::v10::metal {
namespace {
std::atomic<bool>& EncodeThreadSwitch() {
  static std::atomic<bool> requested{REXCVAR_GET(metal_encode_thread)};
  return requested;
}
std::atomic<bool>& Type0BatchingSwitch() {
  static std::atomic<bool> requested{REXCVAR_GET(metal_type0_register_batching)};
  return requested;
}
std::atomic<bool>& CmdcostAllSwitch() {
  static std::atomic<bool> requested{[] {
    const char* env = std::getenv("REX_METAL_CMDCOST_ALL");
    return REXCVAR_GET(metal_cmdcost_all) || (env && env[0] == '1');
  }()};
  return requested;
}
std::atomic<bool>& EncodeNosyncSwitch() {
  static std::atomic<bool> requested{[] {
    const char* env = std::getenv("REX_METAL_ENCODE_NOSYNC");
    if (env && env[0]) return env[0] == '1';
    return REXCVAR_GET(metal_encode_nosync);
  }()};
  return requested;
}
std::atomic<bool>& RegEarlyOutSwitch() {
  static std::atomic<bool> requested{[] {
    const char* env = std::getenv("REX_METAL_REG_EARLY_OUT");
    if (env && env[0]) return env[0] == '1';
    return REXCVAR_GET(metal_reg_early_out);
  }()};
  return requested;
}
std::atomic<bool>& BindlessCacheSwitch() {
  static std::atomic<bool> requested{[] {
    const char* env = std::getenv("REX_METAL_BINDLESS_CACHE");
    if (env && env[0]) return env[0] == '1';
    return REXCVAR_GET(metal_bindless_cache);
  }()};
  return requested;
}
std::atomic<bool>& DrawConstsDirtySwitch() {
  static std::atomic<bool> requested{[] {
    const char* env = std::getenv("REX_METAL_DRAW_CONSTS_DIRTY");
    if (env && env[0]) return env[0] == '1';
    return REXCVAR_GET(metal_draw_consts_dirty);
  }()};
  return requested;
}
}  // namespace

bool EncodeThreadRequested() { return EncodeThreadSwitch().load(std::memory_order_relaxed); }
void RequestEncodeThread(bool on) { EncodeThreadSwitch().store(on, std::memory_order_relaxed); }
bool Type0BatchingRequested() { return Type0BatchingSwitch().load(std::memory_order_relaxed); }
void RequestType0Batching(bool on) { Type0BatchingSwitch().store(on, std::memory_order_relaxed); }
bool CmdcostAllRequested() { return CmdcostAllSwitch().load(std::memory_order_relaxed); }
void RequestCmdcostAll(bool on) { CmdcostAllSwitch().store(on, std::memory_order_relaxed); }
bool EncodeNosyncRequested() { return EncodeNosyncSwitch().load(std::memory_order_relaxed); }
void RequestEncodeNosync(bool on) { EncodeNosyncSwitch().store(on, std::memory_order_relaxed); }
bool RegEarlyOutRequested() { return RegEarlyOutSwitch().load(std::memory_order_relaxed); }
void RequestRegEarlyOut(bool on) { RegEarlyOutSwitch().store(on, std::memory_order_relaxed); }
bool BindlessCacheRequested() { return BindlessCacheSwitch().load(std::memory_order_relaxed); }
void RequestBindlessCache(bool on) { BindlessCacheSwitch().store(on, std::memory_order_relaxed); }
bool DrawConstsDirtyRequested() { return DrawConstsDirtySwitch().load(std::memory_order_relaxed); }
void RequestDrawConstsDirty(bool on) { DrawConstsDirtySwitch().store(on, std::memory_order_relaxed); }
}  // namespace rex::gpu::v10::metal
