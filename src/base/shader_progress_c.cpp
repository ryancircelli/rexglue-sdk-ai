// SPDX-License-Identifier: 0BSD
/**
 * @file        base/shader_progress_c.cpp
 * @brief       Lock-free process-wide C ABI backing store for live shader compile progress.
 */

#include <rex/ui/shader_progress_c.h>

#include <atomic>

namespace {

struct GlobalShaderProgressStore {
  std::atomic<uint32_t> pipelines_pending{0};
  std::atomic<uint32_t> seed_queued{0};
  std::atomic<uint32_t> seed_pending{0};
  std::atomic<uint32_t> active{0};
  std::atomic<bool> precompile_cancelled{false};
};

GlobalShaderProgressStore& Store() {
  static GlobalShaderProgressStore store;
  return store;
}

}  // namespace

extern "C" {

REX_SHADER_PROGRESS_C_API void rex_shader_progress_get(RexShaderCompileProgress* out) {
  if (!out) {
    return;
  }
  const auto& store = Store();
  out->pipelines_pending = store.pipelines_pending.load(std::memory_order_acquire);
  out->seed_queued = store.seed_queued.load(std::memory_order_acquire);
  out->seed_pending = store.seed_pending.load(std::memory_order_acquire);
  out->active = store.active.load(std::memory_order_acquire);
}

REX_SHADER_PROGRESS_C_API void rex_shader_progress_update(uint32_t pipelines_pending,
                                                          uint32_t seed_queued,
                                                          uint32_t seed_pending) {
  auto& store = Store();
  store.pipelines_pending.store(pipelines_pending, std::memory_order_relaxed);
  store.seed_queued.store(seed_queued, std::memory_order_relaxed);
  store.seed_pending.store(seed_pending, std::memory_order_relaxed);
  const uint32_t is_active = (pipelines_pending > 0 || seed_pending > 0) ? 1u : 0u;
  store.active.store(is_active, std::memory_order_release);
}

REX_SHADER_PROGRESS_C_API void rex_shader_progress_reset(void) {
  rex_shader_progress_update(0, 0, 0);
}

REX_SHADER_PROGRESS_C_API void rex_shader_precompile_cancel(void) {
  Store().precompile_cancelled.store(true, std::memory_order_release);
}

REX_SHADER_PROGRESS_C_API int rex_shader_precompile_is_cancelled(void) {
  return Store().precompile_cancelled.load(std::memory_order_acquire) ? 1 : 0;
}

REX_SHADER_PROGRESS_C_API void rex_shader_precompile_reset_cancel(void) {
  Store().precompile_cancelled.store(false, std::memory_order_release);
}

}  // extern "C"
