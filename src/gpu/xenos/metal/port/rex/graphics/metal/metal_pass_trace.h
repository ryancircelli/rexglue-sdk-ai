#pragma once
// [pass-trace] Trace-only per-encoder GPU timing (REX_METAL_GPU_TIME_TRACE=1; REX_METAL_PASS_TRACE=0
// turns just this part off). Every render/compute/blit encoder gets MTLCounterSampleBuffer
// stage-boundary timestamps; rows go to passes-<stamp>-<pid>.csv beside the frame CSV.
// With tracing off every function is a cheap no-op and encoders are created exactly as before.
#include <atomic>
#include <cstdint>

#include "third_party/metal-cpp/Metal/Metal.hpp"

namespace rex::gpu::v10::metal::pass_trace {

namespace detail {
extern std::atomic<bool> g_pass_trace_ready;
extern std::atomic<void (*)(MTL::CommandBuffer*)> g_encode_barrier;
bool EnabledSlow();
MTL::ComputeCommandEncoder* ComputeTraced(MTL::CommandBuffer* cmd,
                                          const char* site, const char* key);
MTL::BlitCommandEncoder* BlitTraced(MTL::CommandBuffer* cmd, const char* site);
}  // namespace detail

struct PassRef {
  void* cb = nullptr;  // internal command-buffer record
  int32_t index = -1;
  explicit operator bool() const { return cb && index >= 0; }
};

inline bool Enabled() {
  return detail::g_pass_trace_ready.load(std::memory_order_relaxed) &&
         detail::EnabledSlow();
}
void Initialize(MTL::Device* device);

// Render pass: attaches sample-buffer indices to the descriptor, which the caller must
// pass to renderCommandEncoder() and then hand to ClearRender() (descriptors are cached).
PassRef BeginRender(MTL::CommandBuffer* cmd, MTL::RenderPassDescriptor* desc,
                    const char* site);
void ClearRender(MTL::RenderPassDescriptor* desc);
void NoteDraw(PassRef pass);
// REX_METAL_PASS_TRACE_PS=1: the pass key also lists its pixel shaders (ucode hash, high 32 bits).
bool ShaderKeysEnabled();
void NoteShader(PassRef pass, uint64_t ps);
void NoteBarrier(PassRef pass);
void NoteFenceWait(PassRef pass);
void EndPass(PassRef pass, const char* end_reason);

// Cross-pass encode thread hook: called before any encoder is created on a
// command buffer outside the draw-pass path, so the worker has finished the
// previous encoder of that buffer.
void SetEncodeBarrier(void (*fn)(MTL::CommandBuffer*));
inline void EncodeBarrier(MTL::CommandBuffer* cmd) {
  if (auto* fn = detail::g_encode_barrier.load(std::memory_order_relaxed)) {
    fn(cmd);
  }
}

// Compute/blit encoders: drop-in replacements for cmd->computeCommandEncoder() /
// cmd->blitCommandEncoder() (same autoreleased ownership).
inline MTL::ComputeCommandEncoder* Compute(MTL::CommandBuffer* cmd,
                                           const char* site) {
  if (!cmd) return nullptr;
  EncodeBarrier(cmd);
  if (!Enabled()) return cmd->computeCommandEncoder();
  return detail::ComputeTraced(cmd, site, nullptr);
}
// Same, with a per-encoder key for the CSV (default: the site). Build the key only when
// Enabled() is true.
inline MTL::ComputeCommandEncoder* Compute(MTL::CommandBuffer* cmd,
                                           const char* site,
                                           const char* key) {
  if (!cmd) return nullptr;
  EncodeBarrier(cmd);
  if (!Enabled()) return cmd->computeCommandEncoder();
  return detail::ComputeTraced(cmd, site, key);
}
inline MTL::BlitCommandEncoder* Blit(MTL::CommandBuffer* cmd,
                                     const char* site) {
  if (!cmd) return nullptr;
  EncodeBarrier(cmd);
  if (!Enabled()) return cmd->blitCommandEncoder();
  return detail::BlitTraced(cmd, site);
}

}  // namespace rex::gpu::v10::metal::pass_trace
