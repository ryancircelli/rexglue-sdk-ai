// SPDX-License-Identifier: 0BSD

// Render encoder recording for a second encode thread
// (metal_encode_thread).
//
// The command processor spends a large share of each split screen frame inside
// Metal's render encoder calls (state setters, useResource, draws). This class
// stands in for the MTL::RenderCommandEncoder the command processor used to
// hold: with metal_encode_thread off every call goes straight to the real
// encoder; with it on, calls are recorded into chunks and a worker thread
// replays them into the real encoder while the command processor carries on
// preparing the next draws.
//
// The split follows mtld3d's threading model (Alexander Theissen, zlib
// licence, licenses/mtld3d-LICENSE): the thread that sees the API records
// compact typed commands into chunked scratch memory, and a native encoder
// thread turns them into Metal calls; anything that needs the real encoder
// synchronously drains the worker first. No mtld3d code is used.
//
// Rules:
//  * Only the command processor thread calls into this object.
//  * endEncoding() and release() drain the worker, so once the command
//    processor ends the encoder every recorded call has reached Metal and the
//    command buffer is free for other encoders or commit.
//  * Sync() drains and returns the real encoder, for the rare paths that hand
//    the encoder to other code (tile resolve, draw pass transfers, geometry and
//    tessellation emulation).
//  * Resources passed to useResource(s) and useHeap are retained until the
//    worker has replayed them, since caches may drop a texture right after
//    declaring it. Buffers (vertex, fragment, index) are retained too, with a
//    small per-chunk dedupe so repeated pool buffers cost one retain.
//    Pipelines and states live in caches for the session and are not
//    retained.

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "third_party/metal-cpp/Metal/Metal.hpp"

namespace rex::gpu::v10::metal {

class DeferredRenderEncoder {
 public:
  DeferredRenderEncoder();
  ~DeferredRenderEncoder();
  DeferredRenderEncoder(const DeferredRenderEncoder&) = delete;
  DeferredRenderEncoder& operator=(const DeferredRenderEncoder&) = delete;

  // Takes over a retained encoder. deferred selects the encode thread for
  // this encoder's lifetime. Returns this.
  DeferredRenderEncoder* Open(MTL::RenderCommandEncoder* real, bool deferred);

  // Cross-pass mode (metal_cmdcost_all): the worker creates the
  // encoder from the command buffer and descriptor (copied here, by value),
  // endEncoding() only queues the end, and nothing drains at pass
  // boundaries. The front end must call Barrier() before it touches the
  // command buffer itself (other encoders, encodeWait/Signal, commit).
  DeferredRenderEncoder* OpenXpass(MTL::CommandBuffer* cmd,
                                   const MTL::RenderPassDescriptor* desc,
                                   bool auxiliary = false);
  // Cross-pass auxiliary compute/blit encoders recorded onto the same stream
  // so non-draw passes on the active command buffer do not force a barrier
  // drain. Caller must ensure no pass is currently open on this recorder.
  DeferredRenderEncoder* OpenXpassCompute(MTL::CommandBuffer* cmd);
  DeferredRenderEncoder* OpenXpassBlit(MTL::CommandBuffer* cmd);
  // Record cmd->encodeWait(event, value) onto the stream when the worker still
  // owns undrained work on cmd. Returns true if deferred, false if the caller
  // should encode directly (after Barrier if needed).
  bool TryDeferEncodeWaitEvent(MTL::CommandBuffer* cmd,
                               const MTL::Event* event, uint64_t value);

  // Parameters for asynchronously finalizing and committing a command buffer on
  // the encode worker thread without blocking the producer thread. Ownership of
  // `cmd` (and `precommit_cmd`, if non-null) transfers to the worker, which
  // commits `precommit_cmd` first (attaching a release-on-complete handler),
  // attaches `completed_handlers` to `cmd`, encodes optional wait/signal
  // events, commits `cmd`, and releases `cmd`.
  struct FinishCommandBufferParams {
    MTL::CommandBuffer* cmd = nullptr;
    MTL::CommandBuffer* precommit_cmd = nullptr;
    std::vector<MTL::HandlerFunction> completed_handlers;
    const MTL::Event* wait_event = nullptr;
    uint64_t wait_value = 0;
    const MTL::Event* signal_event = nullptr;
    uint64_t signal_value = 0;
    void (*before_commit)() = nullptr;
  };
  bool DeferFinishCommandBuffer(FinishCommandBufferParams&& params);
  // Queue a standalone command buffer to be committed on the encode thread so
  // it stays strictly ordered after any pending deferred main-CB commits on the
  // same MTLCommandQueue. Transfers +1 ownership of `cmd`.
  bool DeferCommitStandalone(MTL::CommandBuffer* cmd,
                             void (*before_commit)() = nullptr);
  bool HasPendingCommits() const {
    return pending_commits_completed_.load(std::memory_order_acquire) !=
           pending_commits_published_;
  }
  bool HasUndrainedWorkFor(const MTL::CommandBuffer* cmd) const {
    return xpass_ && ended_undrained_ && (!cmd || xpass_cmd_ == cmd);
  }
  // Waits until all previously deferred command-buffer commits have called
  // enqueue() on the encode thread (reserving their FIFO slot on the shared
  // MTLCommandQueue so another command buffer can be committed behind them
  // while the heavy commit() runs in parallel). Fast lock-free no-op when done.
  void WaitForPendingEnqueues();
  // Waits until all previously deferred command-buffer commits have called
  // commit() on the encode thread. Fast lock-free no-op when none are pending.
  void WaitForPendingCommits();

  // Drains when the worker may still own an ended-or-open encoder of cmd (or
  // any command buffer when cmd is nullptr). Cheap no-op when nothing was
  // recorded since the last drain, while a pass is open, or when cmd is a
  // different command buffer from the one the worker is encoding into.
  void Barrier(MTL::CommandBuffer* cmd = nullptr);
  bool xpass() const { return xpass_; }
  bool pass_open() const { return open_kind_ != OpenKind::kNone; }
  MTL::CommandBuffer* xpass_cmd() const { return xpass_cmd_; }
  void LogXpassStats();

  // Resets the per-render-pass state deduplication cache. Called automatically
  // whenever a new encoder opens, ends, or escapes via Sync().
  void ResetPassState();

  // Drains and returns the real encoder. caller only splits the counters.
  enum class SyncCaller : uint8_t { kOther, kTileResolve, kTransfers, kCount };
  MTL::RenderCommandEncoder* Sync(SyncCaller caller = SyncCaller::kOther);
  // [encode-nosync] A caller recorded its work here instead of Sync().
  void NoteNosync(SyncCaller caller) { ++stats_.nosync_uses[size_t(caller)]; }
  bool deferred() const { return deferred_; }

  // Lifetime (same meaning as on MTL::RenderCommandEncoder).
  void retain() {}
  void release();
  void endEncoding();
  void setLabel(NS::String* label);

  // State.
  void setRenderPipelineState(const MTL::RenderPipelineState* state);
  void setDepthStencilState(const MTL::DepthStencilState* state);
  void setStencilReferenceValue(uint32_t value);
  void setStencilReferenceValues(uint32_t front, uint32_t back);
  void setViewport(MTL::Viewport viewport);
  void setScissorRect(MTL::ScissorRect rect);
  void setBlendColor(float r, float g, float b, float a);
  void setCullMode(MTL::CullMode mode);
  void setFrontFacingWinding(MTL::Winding winding);
  void setTriangleFillMode(MTL::TriangleFillMode mode);
  void setDepthBias(float bias, float slope, float clamp);
  void setDepthClipMode(MTL::DepthClipMode mode);
  void setVisibilityResultMode(MTL::VisibilityResultMode mode,
                               NS::UInteger offset);
  void setTessellationFactorBuffer(const MTL::Buffer* buffer,
                                   NS::UInteger offset, NS::UInteger stride);

  // Buffers.
  void setVertexBuffer(const MTL::Buffer* buffer, NS::UInteger offset,
                       NS::UInteger index);
  void setFragmentBuffer(const MTL::Buffer* buffer, NS::UInteger offset,
                         NS::UInteger index);
  void setObjectBuffer(const MTL::Buffer* buffer, NS::UInteger offset,
                       NS::UInteger index);
  void setMeshBuffer(const MTL::Buffer* buffer, NS::UInteger offset,
                     NS::UInteger index);
  void setVertexBufferOffset(NS::UInteger offset, NS::UInteger index);
  void setFragmentBufferOffset(NS::UInteger offset, NS::UInteger index);
  void setVertexAndFragmentBufferOffset(NS::UInteger offset,
                                        NS::UInteger index);
  void setObjectBufferOffset(NS::UInteger offset, NS::UInteger index);
  void setMeshBufferOffset(NS::UInteger offset, NS::UInteger index);
  void setVertexBytes(const void* bytes, NS::UInteger length,
                      NS::UInteger index);
  void setObjectBytes(const void* bytes, NS::UInteger length,
                      NS::UInteger index);
  void setMeshBytes(const void* bytes, NS::UInteger length, NS::UInteger index);
  void setFragmentBytes(const void* bytes, NS::UInteger length,
                        NS::UInteger index);
  void setVertexTexture(const MTL::Texture* texture, NS::UInteger index);
  void setFragmentTexture(const MTL::Texture* texture, NS::UInteger index);
  void setVertexSamplerState(const MTL::SamplerState* sampler,
                             NS::UInteger index);
  void setFragmentSamplerState(const MTL::SamplerState* sampler,
                               NS::UInteger index);

  // Tile shading ([encode-nosync] tile resolve).
  void setTileBytes(const void* bytes, NS::UInteger length, NS::UInteger index);
  void setTileBuffer(const MTL::Buffer* buffer, NS::UInteger offset,
                     NS::UInteger index);
  void setTileBufferOffset(NS::UInteger offset, NS::UInteger index);
  void setTileTexture(const MTL::Texture* texture, NS::UInteger index);
  // dispatchThreadsPerTile(tileWidth / x_divisor, tileHeight, 1), the tile
  // size read from the real encoder where the dispatch is replayed. A tile
  // width the divisor does not divide drops the dispatch and counts it
  // (tile_dispatch_failures).
  void dispatchThreadsPerTileDivided(uint32_t x_divisor);
  uint64_t tile_dispatch_failures() const {
    return tile_dispatch_failures_.load(std::memory_order_relaxed);
  }

  // Residency and synchronization.
  void useResource(const MTL::Resource* resource, MTL::ResourceUsage usage,
                   MTL::RenderStages stages);
  void useResources(const MTL::Resource* const resources[], NS::UInteger count,
                    MTL::ResourceUsage usage, MTL::RenderStages stages);
  void useHeap(const MTL::Heap* heap);
  void memoryBarrier(MTL::BarrierScope scope, MTL::RenderStages after,
                     MTL::RenderStages before);
  void waitForFence(const MTL::Fence* fence, MTL::RenderStages stages);
  void updateFence(const MTL::Fence* fence, MTL::RenderStages stages);
  void insertDebugSignpost(NS::String* string);

  // Draws.
  void drawPrimitives(MTL::PrimitiveType type, NS::UInteger start,
                      NS::UInteger count, NS::UInteger instances);
  void drawIndexedPrimitives(MTL::PrimitiveType type, NS::UInteger count,
                             MTL::IndexType index_type,
                             const MTL::Buffer* index_buffer,
                             NS::UInteger index_offset);
  void drawIndexedPrimitives(MTL::PrimitiveType type, NS::UInteger count,
                             MTL::IndexType index_type,
                             const MTL::Buffer* index_buffer,
                             NS::UInteger index_offset, NS::UInteger instances,
                             NS::Integer base_vertex,
                             NS::UInteger base_instance);
  void drawPatches(NS::UInteger control_points, NS::UInteger patch_start,
                   NS::UInteger patch_count, const MTL::Buffer* index_buffer,
                   NS::UInteger index_offset, NS::UInteger instances,
                   NS::UInteger base_instance);
  void drawMeshThreadgroups(MTL::Size groups, MTL::Size object_threads,
                            MTL::Size mesh_threads);
  // Metal shader converter runtime draws (IRRuntimeDrawPrimitives /
  // IRRuntimeDrawIndexedPrimitives, non-instanced forms used by IssueDraw).
  void IRDrawPrimitives(MTL::PrimitiveType type, uint64_t start,
                        uint64_t count);
  void IRDrawIndexedPrimitives(MTL::PrimitiveType type, uint64_t count,
                               MTL::IndexType index_type,
                               const MTL::Buffer* index_buffer,
                               uint64_t index_offset, uint64_t instances,
                               int64_t base_vertex, uint64_t base_instance);

  // Deferred compute encoder methods (valid while open_kind_ == kCompute).
  void computeSetLabel(NS::String* label);
  void computePushDebugGroup(NS::String* string);
  void computePopDebugGroup();
  void computeSetComputePipelineState(const MTL::ComputePipelineState* state);
  void computeSetBuffer(const MTL::Buffer* buffer, NS::UInteger offset,
                        NS::UInteger index);
  void computeSetBytes(const void* bytes, NS::UInteger length,
                       NS::UInteger index);
  void computeSetTexture(const MTL::Texture* texture, NS::UInteger index);
  void computeUseResource(const MTL::Resource* resource,
                          MTL::ResourceUsage usage);
  void computeMemoryBarrier(MTL::BarrierScope scope);
  void computeWaitForFence(const MTL::Fence* fence);
  void computeUpdateFence(const MTL::Fence* fence);
  void computeDispatchThreadgroups(MTL::Size threadgroups,
                                   MTL::Size threads_per_group);
  void computeEndEncoding();

  // Deferred blit encoder methods (valid while open_kind_ == kBlit).
  void blitSetLabel(NS::String* label);
  void blitCopyFromBuffer(const MTL::Buffer* source_buffer,
                          NS::UInteger source_offset,
                          const MTL::Buffer* destination_buffer,
                          NS::UInteger destination_offset, NS::UInteger size);
  void blitCopyFromBuffer(const MTL::Buffer* source_buffer,
                          NS::UInteger source_offset,
                          NS::UInteger source_bytes_per_row,
                          NS::UInteger source_bytes_per_image,
                          MTL::Size source_size,
                          const MTL::Texture* destination_texture,
                          NS::UInteger destination_slice,
                          NS::UInteger destination_level,
                          MTL::Origin destination_origin);
  void blitCopyFromTexture(const MTL::Texture* source_texture,
                           NS::UInteger source_slice,
                           NS::UInteger source_level, MTL::Origin source_origin,
                           MTL::Size source_size,
                           const MTL::Texture* destination_texture,
                           NS::UInteger destination_slice,
                           NS::UInteger destination_level,
                           MTL::Origin destination_origin);
  void blitCopyFromTexture(const MTL::Texture* source_texture,
                           const MTL::Texture* destination_texture);
  void blitWaitForFence(const MTL::Fence* fence);
  void blitUpdateFence(const MTL::Fence* fence);
  void blitEndEncoding();

  struct Stats {
    uint64_t chunks = 0;
    uint64_t commands = 0;
    uint64_t drains = 0;
    uint64_t drain_wait_us = 0;
    uint64_t xpass_passes = 0;
    uint64_t xpass_barrier_calls = 0;
    uint64_t xpass_barrier_drains = 0;
    uint64_t xpass_barrier_other_cb_skips = 0;
    uint64_t xpass_deferred_aux_renders = 0;
    uint64_t xpass_deferred_compute = 0;
    uint64_t xpass_deferred_blit = 0;
    uint64_t xpass_deferred_event_waits = 0;
    uint64_t xpass_deferred_commits = 0;
    uint64_t xpass_deferred_standalone_commits = 0;
    uint64_t xpass_commit_waits = 0;
    uint64_t xpass_sync_drains = 0;
    // [encode-nosync] Per SyncCaller: Sync() calls on a deferred encoder,
    // microseconds they waited, and uses recorded instead (NoteNosync).
    uint64_t sync_drains[size_t(SyncCaller::kCount)] = {};
    uint64_t sync_wait_us[size_t(SyncCaller::kCount)] = {};
    uint64_t nosync_uses[size_t(SyncCaller::kCount)] = {};
    // Per-render-pass state deduplication and draw/command emission telemetry.
    uint64_t redundant_state_skips = 0;
    uint64_t draw_calls = 0;
    uint64_t encoder_cmds_emitted = 0;
    uint64_t buffer_offset_upgrades = 0;
  };
  const Stats& stats() const { return stats_; }

 private:
  enum class Op : uint16_t;
  enum class OpenKind : uint8_t { kNone, kRender, kCompute, kBlit };
  struct Chunk {
    std::unique_ptr<uint8_t[]> data;
    size_t size = 0;
    size_t capacity = 0;
    std::vector<const NS::Object*> retained;
    uint32_t draws = 0;
    void EnsureCapacity(size_t needed);
  };

  template <typename T>
  T* Record(Op op, size_t extra_bytes = 0);
  void Retain(const NS::Object* object);
  void RetainOwned(const NS::Object* object);
  void RetainBuffer(const NS::Object* buffer);
  void PublishChunk();
  // Returns the microseconds spent waiting (0 when nothing was pending).
  uint64_t Drain();
  void StartWorker();
  void WorkerMain();
  void Replay(Chunk& chunk);

  enum class BufferStage : uint8_t {
    kVertex = 0,
    kFragment = 1,
    kObject = 2,
    kMesh = 3,
    kTile = 4,
    kCount = 5,
  };
  enum class TextureStage : uint8_t {
    kVertex = 0,
    kFragment = 1,
    kTile = 2,
    kCount = 3,
  };
  enum class SamplerStage : uint8_t {
    kVertex = 0,
    kFragment = 1,
    kCount = 2,
  };
  static constexpr size_t kMaxCachedBufferSlots = 32;
  static constexpr size_t kMaxCachedTextureSlots = 32;
  static constexpr size_t kMaxCachedSamplerSlots = 16;
  static constexpr size_t kMaxInlineBytesCache = 512;

  struct BufferSlotState {
    const MTL::Buffer* buffer = nullptr;
    NS::UInteger offset = 0;
  };
  struct InlineBytesSlot {
    uint16_t length = 0;
    uint8_t data[kMaxInlineBytesCache] = {};
  };
  struct InlineBytesCache {
    std::array<std::array<InlineBytesSlot, kMaxCachedBufferSlots>,
               size_t(BufferStage::kCount)>
        slots = {};
  };

  struct PassState {
    enum Bit : uint32_t {
      kRenderPipeline = 1u << 0,
      kDepthStencil = 1u << 1,
      kStencilRef = 1u << 2,
      kViewport = 1u << 3,
      kScissorRect = 1u << 4,
      kBlendColor = 1u << 5,
      kCullMode = 1u << 6,
      kFrontFacingWinding = 1u << 7,
      kTriangleFillMode = 1u << 8,
      kDepthBias = 1u << 9,
      kDepthClipMode = 1u << 10,
      kVisibilityResult = 1u << 11,
      kTessFactorBuffer = 1u << 12,
    };

    uint32_t valid_mask = 0;
    const MTL::RenderPipelineState* render_pipeline = nullptr;
    const MTL::DepthStencilState* depth_stencil = nullptr;
    uint32_t stencil_ref_front = 0;
    uint32_t stencil_ref_back = 0;
    MTL::Viewport viewport = {};
    MTL::ScissorRect scissor_rect = {};
    float blend_color[4] = {};
    MTL::CullMode cull_mode = MTL::CullModeNone;
    MTL::Winding front_facing_winding = MTL::WindingClockwise;
    MTL::TriangleFillMode triangle_fill_mode = MTL::TriangleFillModeFill;
    float depth_bias[3] = {};
    MTL::DepthClipMode depth_clip_mode = MTL::DepthClipModeClip;
    MTL::VisibilityResultMode visibility_mode =
        MTL::VisibilityResultModeDisabled;
    NS::UInteger visibility_offset = 0;
    const MTL::Buffer* tess_factor_buffer = nullptr;
    NS::UInteger tess_factor_offset = 0;
    NS::UInteger tess_factor_stride = 0;

    std::array<uint32_t, size_t(BufferStage::kCount)> buffer_valid_mask = {};
    std::array<uint32_t, size_t(BufferStage::kCount)> inline_bytes_valid_mask =
        {};
    std::array<std::array<BufferSlotState, kMaxCachedBufferSlots>,
               size_t(BufferStage::kCount)>
        buffers = {};

    std::array<uint32_t, size_t(TextureStage::kCount)> texture_valid_mask = {};
    std::array<std::array<const MTL::Texture*, kMaxCachedTextureSlots>,
               size_t(TextureStage::kCount)>
        textures = {};

    std::array<uint16_t, size_t(SamplerStage::kCount)> sampler_valid_mask = {};
    std::array<std::array<const MTL::SamplerState*, kMaxCachedSamplerSlots>,
               size_t(SamplerStage::kCount)>
        samplers = {};
  };

  // Per-compute-encoder binding cache. Compute dispatches in one encoder keep
  // their pipeline and resource bindings, so repeats can be dropped.
  struct ComputeState {
    const MTL::ComputePipelineState* pipeline = nullptr;
    uint32_t buffer_valid_mask = 0;
    uint32_t texture_valid_mask = 0;
    std::array<BufferSlotState, kMaxCachedBufferSlots> buffers = {};
    std::array<const MTL::Texture*, kMaxCachedTextureSlots> textures = {};
  };

  void EmitBufferBind(BufferStage stage, Op bind_op, Op offset_op,
                      const MTL::Buffer* buffer, NS::UInteger offset,
                      NS::UInteger index);
  void EmitBufferOffset(BufferStage stage, Op offset_op, NS::UInteger offset,
                        NS::UInteger index);
  void EmitInlineBytes(BufferStage stage, Op bytes_op, const void* bytes,
                       NS::UInteger length, NS::UInteger index);
  void EmitTextureBind(TextureStage stage, Op tex_op,
                       const MTL::Texture* texture, NS::UInteger index);
  void EmitSamplerBind(SamplerStage stage, Op sampler_op,
                       const MTL::SamplerState* sampler, NS::UInteger index);

  MTL::RenderCommandEncoder* real_ = nullptr;
  MTL::ComputeCommandEncoder* real_compute_ = nullptr;
  MTL::BlitCommandEncoder* real_blit_ = nullptr;
  bool deferred_ = false;
  bool xpass_ = false;
  OpenKind open_kind_ = OpenKind::kNone;
  MTL::CommandBuffer* xpass_cmd_ = nullptr;
  bool ended_undrained_ = false;  // An End/Event was queued since the last drain.
  Stats stats_;
  PassState pass_state_;
  ComputeState compute_state_;
  std::unique_ptr<InlineBytesCache> inline_bytes_cache_;

  bool worker_waiting_ = false;  // Guarded by mutex_.
  bool drain_waiting_ = false;   // Guarded by mutex_.
  std::atomic<bool> worker_idle_{true};
  std::unique_ptr<Chunk> current_;
  const NS::Object* recent_buffers_[8] = {};
  uint32_t recent_buffer_next_ = 0;
  std::thread worker_;
  std::mutex mutex_;
  std::condition_variable work_cv_;
  std::condition_variable done_cv_;
  std::deque<std::unique_ptr<Chunk>> queue_;
  std::vector<std::unique_ptr<Chunk>> free_chunks_;
  uint64_t published_ = 0;
  std::atomic<uint64_t> completed_{0};
  uint64_t pending_commits_published_ = 0;
  std::atomic<uint64_t> pending_enqueues_completed_{0};
  std::atomic<uint64_t> pending_commits_completed_{0};
  std::atomic<bool> commit_waiter_{false};
  std::atomic<uint64_t> tile_dispatch_failures_{0};
  bool stop_ = false;
};

// [encode-nosync] The render encoder a draw-pass transfer or tile resolve
// encodes into: either a plain Metal encoder (its own pass, or the encode
// thread off) or the deferred encoder of the open draw pass, so those paths
// record onto the encode thread instead of draining it. encoder->method()
// works as on MTL::RenderCommandEncoder for the methods those paths use.
class RenderEncoderRef {
 public:
  RenderEncoderRef() = default;
  RenderEncoderRef(std::nullptr_t) {}
  RenderEncoderRef(MTL::RenderCommandEncoder* real) : real_(real) {}
  RenderEncoderRef(DeferredRenderEncoder* deferred) : deferred_(deferred) {}

  explicit operator bool() const { return real_ || deferred_; }
  const RenderEncoderRef* operator->() const { return this; }
  bool operator==(const RenderEncoderRef& o) const {
    return real_ == o.real_ && deferred_ == o.deferred_;
  }
  bool operator!=(const RenderEncoderRef& o) const { return !(*this == o); }
  // The plain encoder, nullptr for a deferred one.
  MTL::RenderCommandEncoder* real() const { return real_; }
  DeferredRenderEncoder* deferred() const { return deferred_; }

#define REX_ENCODER_REF_FORWARD(method, params, args) \
  void method params const {                         \
    if (deferred_) {                                 \
      deferred_->method args;                        \
    } else {                                         \
      real_->method args;                            \
    }                                                \
  }
  REX_ENCODER_REF_FORWARD(setLabel, (NS::String* label), (label))
  REX_ENCODER_REF_FORWARD(setRenderPipelineState,
                          (const MTL::RenderPipelineState* state), (state))
  REX_ENCODER_REF_FORWARD(setDepthStencilState,
                          (const MTL::DepthStencilState* state), (state))
  REX_ENCODER_REF_FORWARD(setStencilReferenceValue, (uint32_t value), (value))
  REX_ENCODER_REF_FORWARD(setStencilReferenceValues,
                          (uint32_t front, uint32_t back), (front, back))
  REX_ENCODER_REF_FORWARD(setViewport, (MTL::Viewport viewport), (viewport))
  REX_ENCODER_REF_FORWARD(setScissorRect, (MTL::ScissorRect rect), (rect))
  REX_ENCODER_REF_FORWARD(setCullMode, (MTL::CullMode mode), (mode))
  REX_ENCODER_REF_FORWARD(setFrontFacingWinding, (MTL::Winding winding),
                          (winding))
  REX_ENCODER_REF_FORWARD(setTriangleFillMode, (MTL::TriangleFillMode mode),
                          (mode))
  REX_ENCODER_REF_FORWARD(setDepthBias, (float bias, float slope, float clamp),
                          (bias, slope, clamp))
  REX_ENCODER_REF_FORWARD(setDepthClipMode, (MTL::DepthClipMode mode), (mode))
  REX_ENCODER_REF_FORWARD(setVertexBytes,
                          (const void* bytes, NS::UInteger length,
                           NS::UInteger index),
                          (bytes, length, index))
  REX_ENCODER_REF_FORWARD(setFragmentBytes,
                          (const void* bytes, NS::UInteger length,
                           NS::UInteger index),
                          (bytes, length, index))
  REX_ENCODER_REF_FORWARD(setFragmentBuffer,
                          (const MTL::Buffer* buffer, NS::UInteger offset,
                           NS::UInteger index),
                          (buffer, offset, index))
  REX_ENCODER_REF_FORWARD(setVertexTexture,
                          (const MTL::Texture* texture, NS::UInteger index),
                          (texture, index))
  REX_ENCODER_REF_FORWARD(setFragmentTexture,
                          (const MTL::Texture* texture, NS::UInteger index),
                          (texture, index))
  REX_ENCODER_REF_FORWARD(setVertexSamplerState,
                          (const MTL::SamplerState* sampler,
                           NS::UInteger index),
                          (sampler, index))
  REX_ENCODER_REF_FORWARD(setFragmentSamplerState,
                          (const MTL::SamplerState* sampler,
                           NS::UInteger index),
                          (sampler, index))
  REX_ENCODER_REF_FORWARD(setTileBytes,
                          (const void* bytes, NS::UInteger length,
                           NS::UInteger index),
                          (bytes, length, index))
  REX_ENCODER_REF_FORWARD(setTileBuffer,
                          (const MTL::Buffer* buffer, NS::UInteger offset,
                           NS::UInteger index),
                          (buffer, offset, index))
  REX_ENCODER_REF_FORWARD(setTileBufferOffset,
                          (NS::UInteger offset, NS::UInteger index),
                          (offset, index))
  REX_ENCODER_REF_FORWARD(setTileTexture,
                          (const MTL::Texture* texture, NS::UInteger index),
                          (texture, index))
  REX_ENCODER_REF_FORWARD(useResource,
                          (const MTL::Resource* resource,
                           MTL::ResourceUsage usage, MTL::RenderStages stages),
                          (resource, usage, stages))
  void drawPrimitives(MTL::PrimitiveType type, NS::UInteger start,
                      NS::UInteger count) const {
    if (deferred_) {
      deferred_->drawPrimitives(type, start, count, NS::UInteger(1));
    } else {
      real_->drawPrimitives(type, start, count);
    }
  }
  REX_ENCODER_REF_FORWARD(drawPrimitives,
                          (MTL::PrimitiveType type, NS::UInteger start,
                           NS::UInteger count, NS::UInteger instances),
                          (type, start, count, instances))
  REX_ENCODER_REF_FORWARD(endEncoding, (), ())
#undef REX_ENCODER_REF_FORWARD

 private:
  MTL::RenderCommandEncoder* real_ = nullptr;
  DeferredRenderEncoder* deferred_ = nullptr;
};

// Lightweight handle for a compute command encoder that may be either a real
// MTL::ComputeCommandEncoder or recorded onto the cross-pass encode thread.
class ComputeEncoderRef {
 public:
  ComputeEncoderRef() = default;
  ComputeEncoderRef(std::nullptr_t) {}
  ComputeEncoderRef(MTL::ComputeCommandEncoder* real) : real_(real) {}
  ComputeEncoderRef(DeferredRenderEncoder* deferred) : deferred_(deferred) {}

  explicit operator bool() const { return real_ || deferred_; }
  const ComputeEncoderRef* operator->() const { return this; }
  bool operator==(const ComputeEncoderRef& o) const {
    return real_ == o.real_ && deferred_ == o.deferred_;
  }
  bool operator!=(const ComputeEncoderRef& o) const { return !(*this == o); }
  MTL::ComputeCommandEncoder* real() const { return real_; }
  DeferredRenderEncoder* deferred() const { return deferred_; }

  void retain() const {
    if (real_) real_->retain();
  }
  void release() const {
    if (real_) real_->release();
  }
  void setLabel(NS::String* label) const {
    if (deferred_) {
      deferred_->computeSetLabel(label);
    } else {
      real_->setLabel(label);
    }
  }
  void pushDebugGroup(NS::String* string) const {
    if (deferred_) {
      deferred_->computePushDebugGroup(string);
    } else {
      real_->pushDebugGroup(string);
    }
  }
  void popDebugGroup() const {
    if (deferred_) {
      deferred_->computePopDebugGroup();
    } else {
      real_->popDebugGroup();
    }
  }
  void setComputePipelineState(const MTL::ComputePipelineState* state) const {
    if (deferred_) {
      deferred_->computeSetComputePipelineState(state);
    } else {
      real_->setComputePipelineState(state);
    }
  }
  void setBuffer(const MTL::Buffer* buffer, NS::UInteger offset,
                 NS::UInteger index) const {
    if (deferred_) {
      deferred_->computeSetBuffer(buffer, offset, index);
    } else {
      real_->setBuffer(buffer, offset, index);
    }
  }
  void setBytes(const void* bytes, NS::UInteger length,
                NS::UInteger index) const {
    if (deferred_) {
      deferred_->computeSetBytes(bytes, length, index);
    } else {
      real_->setBytes(bytes, length, index);
    }
  }
  void setTexture(const MTL::Texture* texture, NS::UInteger index) const {
    if (deferred_) {
      deferred_->computeSetTexture(texture, index);
    } else {
      real_->setTexture(texture, index);
    }
  }
  void useResource(const MTL::Resource* resource,
                   MTL::ResourceUsage usage) const {
    if (deferred_) {
      deferred_->computeUseResource(resource, usage);
    } else {
      real_->useResource(resource, usage);
    }
  }
  void memoryBarrier(MTL::BarrierScope scope) const {
    if (deferred_) {
      deferred_->computeMemoryBarrier(scope);
    } else {
      real_->memoryBarrier(scope);
    }
  }
  void waitForFence(const MTL::Fence* fence) const {
    if (deferred_) {
      deferred_->computeWaitForFence(fence);
    } else {
      real_->waitForFence(fence);
    }
  }
  void updateFence(const MTL::Fence* fence) const {
    if (deferred_) {
      deferred_->computeUpdateFence(fence);
    } else {
      real_->updateFence(fence);
    }
  }
  void dispatchThreadgroups(MTL::Size threadgroups,
                            MTL::Size threads_per_group) const {
    if (deferred_) {
      deferred_->computeDispatchThreadgroups(threadgroups, threads_per_group);
    } else {
      real_->dispatchThreadgroups(threadgroups, threads_per_group);
    }
  }
  void endEncoding() const {
    if (deferred_) {
      deferred_->computeEndEncoding();
    } else {
      real_->endEncoding();
    }
  }

 private:
  MTL::ComputeCommandEncoder* real_ = nullptr;
  DeferredRenderEncoder* deferred_ = nullptr;
};

// Lightweight handle for a blit command encoder that may be either a real
// MTL::BlitCommandEncoder or recorded onto the cross-pass encode thread.
class BlitEncoderRef {
 public:
  BlitEncoderRef() = default;
  BlitEncoderRef(std::nullptr_t) {}
  BlitEncoderRef(MTL::BlitCommandEncoder* real) : real_(real) {}
  BlitEncoderRef(DeferredRenderEncoder* deferred) : deferred_(deferred) {}

  explicit operator bool() const { return real_ || deferred_; }
  const BlitEncoderRef* operator->() const { return this; }
  bool operator==(const BlitEncoderRef& o) const {
    return real_ == o.real_ && deferred_ == o.deferred_;
  }
  bool operator!=(const BlitEncoderRef& o) const { return !(*this == o); }
  MTL::BlitCommandEncoder* real() const { return real_; }
  DeferredRenderEncoder* deferred() const { return deferred_; }

  void retain() const {
    if (real_) real_->retain();
  }
  void release() const {
    if (real_) real_->release();
  }
  void setLabel(NS::String* label) const {
    if (deferred_) {
      deferred_->blitSetLabel(label);
    } else {
      real_->setLabel(label);
    }
  }
  void copyFromBuffer(const MTL::Buffer* source_buffer,
                      NS::UInteger source_offset,
                      const MTL::Buffer* destination_buffer,
                      NS::UInteger destination_offset,
                      NS::UInteger size) const {
    if (deferred_) {
      deferred_->blitCopyFromBuffer(source_buffer, source_offset,
                                    destination_buffer, destination_offset,
                                    size);
    } else {
      real_->copyFromBuffer(source_buffer, source_offset, destination_buffer,
                            destination_offset, size);
    }
  }
  void copyFromBuffer(const MTL::Buffer* source_buffer,
                      NS::UInteger source_offset,
                      NS::UInteger source_bytes_per_row,
                      NS::UInteger source_bytes_per_image,
                      MTL::Size source_size,
                      const MTL::Texture* destination_texture,
                      NS::UInteger destination_slice,
                      NS::UInteger destination_level,
                      MTL::Origin destination_origin) const {
    if (deferred_) {
      deferred_->blitCopyFromBuffer(
          source_buffer, source_offset, source_bytes_per_row,
          source_bytes_per_image, source_size, destination_texture,
          destination_slice, destination_level, destination_origin);
    } else {
      real_->copyFromBuffer(
          source_buffer, source_offset, source_bytes_per_row,
          source_bytes_per_image, source_size, destination_texture,
          destination_slice, destination_level, destination_origin);
    }
  }
  void copyFromTexture(const MTL::Texture* source_texture,
                       NS::UInteger source_slice, NS::UInteger source_level,
                       MTL::Origin source_origin, MTL::Size source_size,
                       const MTL::Texture* destination_texture,
                       NS::UInteger destination_slice,
                       NS::UInteger destination_level,
                       MTL::Origin destination_origin) const {
    if (deferred_) {
      deferred_->blitCopyFromTexture(
          source_texture, source_slice, source_level, source_origin,
          source_size, destination_texture, destination_slice,
          destination_level, destination_origin);
    } else {
      real_->copyFromTexture(
          source_texture, source_slice, source_level, source_origin,
          source_size, destination_texture, destination_slice,
          destination_level, destination_origin);
    }
  }
  void copyFromTexture(const MTL::Texture* source_texture,
                       const MTL::Texture* destination_texture) const {
    if (deferred_) {
      deferred_->blitCopyFromTexture(source_texture, destination_texture);
    } else {
      real_->copyFromTexture(source_texture, destination_texture);
    }
  }
  void waitForFence(const MTL::Fence* fence) const {
    if (deferred_) {
      deferred_->blitWaitForFence(fence);
    } else {
      real_->waitForFence(fence);
    }
  }
  void updateFence(const MTL::Fence* fence) const {
    if (deferred_) {
      deferred_->blitUpdateFence(fence);
    } else {
      real_->updateFence(fence);
    }
  }
  void endEncoding() const {
    if (deferred_) {
      deferred_->blitEndEncoding();
    } else {
      real_->endEncoding();
    }
  }

 private:
  MTL::BlitCommandEncoder* real_ = nullptr;
  DeferredRenderEncoder* deferred_ = nullptr;
};

}  // namespace rex::gpu::v10::metal
