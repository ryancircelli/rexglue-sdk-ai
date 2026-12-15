// SPDX-License-Identifier: 0BSD

// Render encoder recording for a second encode thread. See
// metal_deferred_render_encoder.h; threading design after mtld3d
// (licenses/mtld3d-LICENSE).

#include "rex/graphics/metal/metal_deferred_render_encoder.h"

#include <pthread.h>

#include <chrono>
#include <cstring>

#include "rex/graphics/swap_hook.h"
#include "rex/logging.h"

#ifndef IR_RUNTIME_METALCPP
#define IR_RUNTIME_METALCPP
#endif
#include "third_party/metal-shader-converter/include/metal_irconverter_runtime.h"

namespace rex::gpu::v10::metal {

enum class DeferredRenderEncoder::Op : uint16_t {
  kSetLabel,
  kSetRenderPipelineState,
  kSetDepthStencilState,
  kSetStencilReferenceValue,
  kSetStencilReferenceValues,
  kSetViewport,
  kSetScissorRect,
  kSetBlendColor,
  kSetCullMode,
  kSetFrontFacingWinding,
  kSetTriangleFillMode,
  kSetDepthBias,
  kSetDepthClipMode,
  kSetVisibilityResultMode,
  kSetTessellationFactorBuffer,
  kSetVertexBuffer,
  kSetFragmentBuffer,
  kSetObjectBuffer,
  kSetMeshBuffer,
  kSetVertexBufferOffset,
  kSetFragmentBufferOffset,
  kSetVertexAndFragmentBufferOffset,
  kSetObjectBufferOffset,
  kSetMeshBufferOffset,
  kSetVertexBytes,
  kSetObjectBytes,
  kSetMeshBytes,
  kUseResource,
  kUseResources,
  kUseHeap,
  kMemoryBarrier,
  kWaitForFence,
  kUpdateFence,
  kInsertDebugSignpost,
  kDrawPrimitives,
  kDrawIndexedPrimitives,
  kDrawIndexedPrimitivesFull,
  kDrawPatches,
  kDrawMeshThreadgroups,
  kEndEncoding,
  kBegin,
  kSetFragmentBytes,
  kSetVertexTexture,
  kSetFragmentTexture,
  kSetVertexSamplerState,
  kSetFragmentSamplerState,
  kSetTileBytes,
  kSetTileBuffer,
  kSetTileBufferOffset,
  kSetTileTexture,
  kDispatchThreadsPerTileDivided,
  kEncodeWaitEvent,
  kBeginCompute,
  kComputeSetLabel,
  kComputePushDebugGroup,
  kComputePopDebugGroup,
  kComputeSetPipelineState,
  kComputeSetBuffer,
  kComputeSetBufferOffset,
  kComputeSetBytes,
  kComputeSetTexture,
  kComputeUseResource,
  kComputeMemoryBarrier,
  kComputeWaitForFence,
  kComputeUpdateFence,
  kComputeDispatchThreadgroups,
  kEndCompute,
  kBeginBlit,
  kBlitSetLabel,
  kBlitCopyBufferToBuffer,
  kBlitCopyBufferToTexture,
  kBlitCopyTextureToTexture,
  kBlitCopyTextureWhole,
  kBlitWaitForFence,
  kBlitUpdateFence,
  kEndBlit,
  kFinishCommandBuffer,
  kCommitStandalone,
};

namespace {

// Commands start with this header; the payload struct follows, then any
// variable bytes. Everything is 8-byte aligned.
struct Header {
  uint16_t op;
  uint16_t pad;
  uint32_t size;  // Whole command including the header.
};

constexpr size_t Align8(size_t n) { return (n + 7) & ~size_t(7); }

// Hand a chunk to the worker after this many draws or bytes, so it starts on
// a pass long before the pass ends.
constexpr uint32_t kChunkDraws = 48;
constexpr size_t kChunkBytes = 48 * 1024;

struct PtrArg {
  const void* object;
};
struct BufferArg {
  const MTL::Buffer* buffer;
  NS::UInteger offset;
  NS::UInteger index;
};
struct OffsetArg {
  NS::UInteger offset;
  NS::UInteger index;
};
struct BytesArg {
  NS::UInteger length;
  NS::UInteger index;
};
struct U32Arg {
  uint32_t value;
};
struct StencilRefsArg {
  uint32_t front;
  uint32_t back;
};
struct SamplerArg {
  const MTL::SamplerState* sampler;
  NS::UInteger index;
};
struct FloatsArg {
  float v[4];
};
struct ResourceArg {
  const MTL::Resource* resource;
  MTL::ResourceUsage usage;
  MTL::RenderStages stages;
};
struct ResourcesArg {
  NS::UInteger count;
  MTL::ResourceUsage usage;
  MTL::RenderStages stages;
};
struct BarrierArg {
  MTL::BarrierScope scope;
  MTL::RenderStages after;
  MTL::RenderStages before;
};
struct FenceArg {
  const MTL::Fence* fence;
  MTL::RenderStages stages;
};
struct VisibilityArg {
  MTL::VisibilityResultMode mode;
  NS::UInteger offset;
};
struct DrawArg {
  MTL::PrimitiveType type;
  NS::UInteger start;
  NS::UInteger count;
  NS::UInteger instances;
};
struct DrawIndexedArg {
  MTL::PrimitiveType type;
  NS::UInteger count;
  MTL::IndexType index_type;
  const MTL::Buffer* index_buffer;
  NS::UInteger index_offset;
  NS::UInteger instances;
  NS::Integer base_vertex;
  NS::UInteger base_instance;
};
struct PatchesArg {
  NS::UInteger control_points;
  NS::UInteger patch_start;
  NS::UInteger patch_count;
  const MTL::Buffer* index_buffer;
  NS::UInteger index_offset;
  NS::UInteger instances;
  NS::UInteger base_instance;
};
struct MeshArg {
  MTL::Size groups;
  MTL::Size object_threads;
  MTL::Size mesh_threads;
};
struct TextureArg {
  const MTL::Texture* texture;
  NS::UInteger index;
};
struct EmptyArg {};
struct BeginArg {
  MTL::CommandBuffer* cmd;
  MTL::RenderPassDescriptor* desc;
};
struct BeginCmdArg {
  MTL::CommandBuffer* cmd;
};
struct WaitEventArg {
  MTL::CommandBuffer* cmd;
  const MTL::Event* event;
  uint64_t value;
};
struct ComputeUseResourceArg {
  const MTL::Resource* resource;
  MTL::ResourceUsage usage;
};
struct ComputeDispatchArg {
  MTL::Size threadgroups;
  MTL::Size threads_per_group;
};
struct BlitCopyBufferArg {
  const MTL::Buffer* src;
  NS::UInteger src_offset;
  const MTL::Buffer* dst;
  NS::UInteger dst_offset;
  NS::UInteger size;
};
struct BlitCopyBufferToTextureArg {
  const MTL::Buffer* src;
  NS::UInteger src_offset;
  NS::UInteger bytes_per_row;
  NS::UInteger bytes_per_image;
  MTL::Size size;
  const MTL::Texture* dst;
  NS::UInteger dst_slice;
  NS::UInteger dst_level;
  MTL::Origin dst_origin;
};
struct BlitCopyTextureArg {
  const MTL::Texture* src;
  NS::UInteger src_slice;
  NS::UInteger src_level;
  MTL::Origin src_origin;
  MTL::Size size;
  const MTL::Texture* dst;
  NS::UInteger dst_slice;
  NS::UInteger dst_level;
  MTL::Origin dst_origin;
};
struct BlitCopyTextureWholeArg {
  const MTL::Texture* src;
  const MTL::Texture* dst;
};
struct FinishCommandBufferArg {
  MTL::CommandBuffer* cmd;
  MTL::CommandBuffer* precommit_cmd;
  std::vector<MTL::HandlerFunction>* completed_handlers;
  const MTL::Event* wait_event;
  uint64_t wait_value;
  const MTL::Event* signal_event;
  uint64_t signal_value;
  void (*before_commit)();
};
struct CommitStandaloneArg {
  MTL::CommandBuffer* cmd;
  void (*before_commit)();
};

// Backpressure bound for queued deferred command-buffer commits so bursty
// intra-frame submission patterns cannot grow unboundedly ahead of the worker.
constexpr uint64_t kMaxPendingDeferredCommits = 16;

}  // namespace

void DeferredRenderEncoder::Chunk::EnsureCapacity(size_t needed) {
  if (needed <= capacity) {
    return;
  }
  size_t next = capacity ? capacity * 2 : (kChunkBytes + 4096);
  while (next < needed) {
    next *= 2;
  }
  auto buf = std::make_unique<uint8_t[]>(next);
  if (size) {
    std::memcpy(buf.get(), data.get(), size);
  }
  data = std::move(buf);
  capacity = next;
}

DeferredRenderEncoder::DeferredRenderEncoder() = default;

DeferredRenderEncoder::~DeferredRenderEncoder() {
  if (worker_.joinable()) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    work_cv_.notify_one();
    worker_.join();
  }
}

void DeferredRenderEncoder::ResetPassState() {
  pass_state_.valid_mask = 0;
  pass_state_.buffer_valid_mask.fill(0);
  pass_state_.inline_bytes_valid_mask.fill(0);
  pass_state_.texture_valid_mask.fill(0);
  pass_state_.sampler_valid_mask.fill(0);
  compute_state_.pipeline = nullptr;
  compute_state_.buffer_valid_mask = 0;
  compute_state_.texture_valid_mask = 0;
}

DeferredRenderEncoder* DeferredRenderEncoder::Open(
    MTL::RenderCommandEncoder* real, bool deferred) {
  if (xpass_ && (ended_undrained_ || HasPendingCommits())) {
    Drain();
    ended_undrained_ = false;
  }
  ResetPassState();
  real_ = real;
  deferred_ = deferred;
  xpass_ = false;
  open_kind_ = OpenKind::kNone;
  xpass_cmd_ = nullptr;
  if (deferred_ && !worker_.joinable()) {
    StartWorker();
  }
  return this;
}

DeferredRenderEncoder* DeferredRenderEncoder::OpenXpass(
    MTL::CommandBuffer* cmd, const MTL::RenderPassDescriptor* desc,
    bool auxiliary) {
  if (xpass_ && ended_undrained_ && xpass_cmd_ && xpass_cmd_ != cmd) {
    Drain();
    ended_undrained_ = false;
    xpass_cmd_ = nullptr;
  }
  ResetPassState();
  deferred_ = true;
  xpass_ = true;
  if (!worker_.joinable()) {
    StartWorker();
  }
  auto* copy = static_cast<MTL::RenderPassDescriptor*>(
      const_cast<MTL::RenderPassDescriptor*>(desc)->copy());
  BeginArg* arg = Record<BeginArg>(Op::kBegin);
  arg->cmd = cmd;
  arg->desc = copy;
  Retain(cmd);
  RetainOwned(copy);  // Transfers ownership from copy() until replayed.
  xpass_cmd_ = cmd;
  open_kind_ = OpenKind::kRender;
  ++stats_.xpass_passes;
  if (auxiliary) {
    ++stats_.xpass_deferred_aux_renders;
  }
  return this;
}

DeferredRenderEncoder* DeferredRenderEncoder::OpenXpassCompute(
    MTL::CommandBuffer* cmd) {
  if (xpass_ && ended_undrained_ && xpass_cmd_ && xpass_cmd_ != cmd) {
    Drain();
    ended_undrained_ = false;
    xpass_cmd_ = nullptr;
  }
  ResetPassState();
  deferred_ = true;
  xpass_ = true;
  if (!worker_.joinable()) {
    StartWorker();
  }
  BeginCmdArg* arg = Record<BeginCmdArg>(Op::kBeginCompute);
  arg->cmd = cmd;
  Retain(cmd);
  xpass_cmd_ = cmd;
  open_kind_ = OpenKind::kCompute;
  ++stats_.xpass_deferred_compute;
  return this;
}

DeferredRenderEncoder* DeferredRenderEncoder::OpenXpassBlit(
    MTL::CommandBuffer* cmd) {
  if (xpass_ && ended_undrained_ && xpass_cmd_ && xpass_cmd_ != cmd) {
    Drain();
    ended_undrained_ = false;
    xpass_cmd_ = nullptr;
  }
  ResetPassState();
  deferred_ = true;
  xpass_ = true;
  if (!worker_.joinable()) {
    StartWorker();
  }
  BeginCmdArg* arg = Record<BeginCmdArg>(Op::kBeginBlit);
  arg->cmd = cmd;
  Retain(cmd);
  xpass_cmd_ = cmd;
  open_kind_ = OpenKind::kBlit;
  ++stats_.xpass_deferred_blit;
  return this;
}

bool DeferredRenderEncoder::TryDeferEncodeWaitEvent(MTL::CommandBuffer* cmd,
                                                    const MTL::Event* event,
                                                    uint64_t value) {
  if (!xpass_ || !cmd || !event || open_kind_ != OpenKind::kNone ||
      !ended_undrained_ || xpass_cmd_ != cmd) {
    return false;
  }
  WaitEventArg* arg = Record<WaitEventArg>(Op::kEncodeWaitEvent);
  arg->cmd = cmd;
  arg->event = event;
  arg->value = value;
  Retain(cmd);
  Retain(event);
  ++stats_.xpass_deferred_event_waits;
  return true;
}

bool DeferredRenderEncoder::DeferFinishCommandBuffer(
    FinishCommandBufferParams&& params) {
  if (!xpass_ || !params.cmd || open_kind_ != OpenKind::kNone) {
    return false;
  }
  if (ended_undrained_ && xpass_cmd_ && xpass_cmd_ != params.cmd) {
    Drain();
    ended_undrained_ = false;
    xpass_cmd_ = nullptr;
  }
  if (!worker_.joinable()) {
    StartWorker();
  }
  // Keep queued commits bounded if a caller submits a burst of command buffers
  // faster than the encode worker replays them.
  if (pending_commits_published_ -
          pending_commits_completed_.load(std::memory_order_acquire) >=
      kMaxPendingDeferredCommits) {
    WaitForPendingCommits();
  }
  std::vector<MTL::HandlerFunction>* handlers_ptr = nullptr;
  if (!params.completed_handlers.empty()) {
    handlers_ptr = new std::vector<MTL::HandlerFunction>(
        std::move(params.completed_handlers));
  }
  *Record<FinishCommandBufferArg>(Op::kFinishCommandBuffer) =
      FinishCommandBufferArg{
          params.cmd,          params.precommit_cmd, handlers_ptr,
          params.wait_event,   params.wait_value,    params.signal_event,
          params.signal_value, params.before_commit};
  if (params.wait_event) {
    Retain(params.wait_event);
  }
  if (params.signal_event) {
    Retain(params.signal_event);
  }
  ended_undrained_ = false;
  xpass_cmd_ = nullptr;
  ++pending_commits_published_;
  ++stats_.xpass_deferred_commits;
  PublishChunk();
  return true;
}

bool DeferredRenderEncoder::DeferCommitStandalone(MTL::CommandBuffer* cmd,
                                                  void (*before_commit)()) {
  if (!xpass_ || !cmd) {
    return false;
  }
  if (!worker_.joinable()) {
    StartWorker();
  }
  if (pending_commits_published_ -
          pending_commits_completed_.load(std::memory_order_acquire) >=
      kMaxPendingDeferredCommits) {
    WaitForPendingCommits();
  }
  *Record<CommitStandaloneArg>(Op::kCommitStandalone) =
      CommitStandaloneArg{cmd, before_commit};
  ++pending_commits_published_;
  ++stats_.xpass_deferred_standalone_commits;
  PublishChunk();
  return true;
}

void DeferredRenderEncoder::WaitForPendingEnqueues() {
  if (pending_enqueues_completed_.load(std::memory_order_acquire) ==
      pending_commits_published_) {
    return;
  }
  ++stats_.xpass_commit_waits;
  auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 256; ++i) {
    if (pending_enqueues_completed_.load(std::memory_order_acquire) ==
        pending_commits_published_) {
      break;
    }
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
  }
  if (pending_enqueues_completed_.load(std::memory_order_acquire) !=
      pending_commits_published_) {
    std::unique_lock<std::mutex> lock(mutex_);
    commit_waiter_.store(true, std::memory_order_seq_cst);
    drain_waiting_ = true;
    done_cv_.wait(lock, [this]() {
      return pending_enqueues_completed_.load(std::memory_order_seq_cst) ==
             pending_commits_published_;
    });
    drain_waiting_ = false;
    commit_waiter_.store(false, std::memory_order_seq_cst);
  }
  const uint64_t waited_ns = uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - start)
          .count());
  rex::gpu::v10::GetPerfStats().ns_encode_wait.fetch_add(
      waited_ns, std::memory_order_relaxed);
  stats_.drain_wait_us += waited_ns / 1000;
}

void DeferredRenderEncoder::WaitForPendingCommits() {
  if (pending_commits_completed_.load(std::memory_order_acquire) ==
      pending_commits_published_) {
    return;
  }
  ++stats_.xpass_commit_waits;
  auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 256; ++i) {
    if (pending_commits_completed_.load(std::memory_order_acquire) ==
        pending_commits_published_) {
      break;
    }
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
  }
  if (pending_commits_completed_.load(std::memory_order_acquire) !=
      pending_commits_published_) {
    std::unique_lock<std::mutex> lock(mutex_);
    commit_waiter_.store(true, std::memory_order_seq_cst);
    drain_waiting_ = true;
    done_cv_.wait(lock, [this]() {
      return pending_commits_completed_.load(std::memory_order_seq_cst) ==
             pending_commits_published_;
    });
    drain_waiting_ = false;
    commit_waiter_.store(false, std::memory_order_seq_cst);
  }
  const uint64_t waited_ns = uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - start)
          .count());
  rex::gpu::v10::GetPerfStats().ns_encode_wait.fetch_add(
      waited_ns, std::memory_order_relaxed);
  stats_.drain_wait_us += waited_ns / 1000;
}

void DeferredRenderEncoder::Barrier(MTL::CommandBuffer* cmd) {
  if (!xpass_) {
    return;
  }
  ++stats_.xpass_barrier_calls;
  if (open_kind_ != OpenKind::kNone) {
    return;
  }
  if (!ended_undrained_) {
    if (!cmd && HasPendingCommits()) {
      WaitForPendingCommits();
    }
    return;
  }
  if (cmd && xpass_cmd_ && cmd != xpass_cmd_) {
    ++stats_.xpass_barrier_other_cb_skips;
    return;
  }
  ++stats_.xpass_barrier_drains;
  Drain();
  ended_undrained_ = false;
  xpass_cmd_ = nullptr;
}

void DeferredRenderEncoder::LogXpassStats() {
  const auto& sd = stats_.sync_drains;
  const auto& sw = stats_.sync_wait_us;
  const auto& nu = stats_.nosync_uses;
  constexpr size_t kO = size_t(SyncCaller::kOther);
  constexpr size_t kT = size_t(SyncCaller::kTileResolve);
  constexpr size_t kX = size_t(SyncCaller::kTransfers);
  // [encode-nosync] per-caller drains, also without xpass.
  REXLOG_WARN(
      "encode-thread sync: drains tile_resolve={} transfers={} other={} "
      "wait_us tile_resolve={} transfers={} other={} nosync tile_resolve={} "
      "transfers={} tile_dispatch_failures={}",
      sd[kT], sd[kX], sd[kO], sw[kT], sw[kX], sw[kO], nu[kT], nu[kX],
      tile_dispatch_failures());
  const uint64_t total_cmds =
      stats_.encoder_cmds_emitted + stats_.redundant_state_skips;
  const double skip_pct =
      total_cmds ? (100.0 * double(stats_.redundant_state_skips) /
                    double(total_cmds))
                 : 0.0;
  REXLOG_WARN(
      "encode-thread state-dedup: draw_calls={} encoder_cmds_emitted={} "
      "redundant_state_skips={} ({:.1f}%) buffer_offset_upgrades={}",
      stats_.draw_calls, stats_.encoder_cmds_emitted,
      stats_.redundant_state_skips, skip_pct, stats_.buffer_offset_upgrades);
  if (!xpass_) {
    return;
  }
  REXLOG_WARN(
      "encode-thread xpass: passes={} barrier_calls={} barrier_drains={} "
      "sync_drains={} drain_blocked={} drain_wait_us={} other_cb_skips={} "
      "def_render={} def_compute={} def_blit={} def_waits={} def_commits={} "
      "def_sa_commits={} commit_waits={}",
      stats_.xpass_passes, stats_.xpass_barrier_calls,
      stats_.xpass_barrier_drains, stats_.xpass_sync_drains, stats_.drains,
      stats_.drain_wait_us, stats_.xpass_barrier_other_cb_skips,
      stats_.xpass_deferred_aux_renders, stats_.xpass_deferred_compute,
      stats_.xpass_deferred_blit, stats_.xpass_deferred_event_waits,
      stats_.xpass_deferred_commits, stats_.xpass_deferred_standalone_commits,
      stats_.xpass_commit_waits);
}

void DeferredRenderEncoder::StartWorker() {
  worker_ = std::thread([this]() {
    pthread_setname_np("GPU Encode");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    WorkerMain();
  });
}

template <typename T>
T* DeferredRenderEncoder::Record(Op op, size_t extra_bytes) {
  if (!current_) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!free_chunks_.empty()) {
      current_ = std::move(free_chunks_.back());
      free_chunks_.pop_back();
    }
  }
  if (!current_) {
    current_ = std::make_unique<Chunk>();
    current_->EnsureCapacity(kChunkBytes + 4096);
  }
  const size_t size = sizeof(Header) + Align8(sizeof(T)) + Align8(extra_bytes);
  const size_t at = current_->size;
  current_->EnsureCapacity(at + size);
  current_->size = at + size;
  uint8_t* base = current_->data.get() + at;
  auto* header = reinterpret_cast<Header*>(base);
  header->op = uint16_t(op);
  header->pad = 0;
  header->size = uint32_t(size);
  ++stats_.commands;
  return reinterpret_cast<T*>(base + sizeof(Header));
}

void DeferredRenderEncoder::Retain(const NS::Object* object) {
  if (object) {
    const_cast<NS::Object*>(object)->retain();
    current_->retained.push_back(object);
  }
}

void DeferredRenderEncoder::RetainOwned(const NS::Object* object) {
  if (object) {
    current_->retained.push_back(object);
  }
}

void DeferredRenderEncoder::RetainBuffer(const NS::Object* buffer) {
  if (!buffer) {
    return;
  }
  for (const NS::Object* recent : recent_buffers_) {
    if (recent == buffer) {
      return;
    }
  }
  Retain(buffer);
  recent_buffers_[recent_buffer_next_++ & 7] = buffer;
}

void DeferredRenderEncoder::PublishChunk() {
  if (!current_ || current_->size == 0) {
    return;
  }
  std::memset(recent_buffers_, 0, sizeof(recent_buffers_));
  bool wake;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.push_back(std::move(current_));
    ++published_;
    wake = worker_waiting_;
  }
  ++stats_.chunks;
  // Skip the wakeup syscall while the worker is still busy with earlier
  // chunks; it rechecks the queue before it sleeps.
  if (wake) {
    work_cv_.notify_one();
  }
}

uint64_t DeferredRenderEncoder::Drain() {
  PublishChunk();
  if (completed_.load(std::memory_order_acquire) == published_) {
    return 0;
  }
  ++stats_.drains;
  auto start = std::chrono::steady_clock::now();
  // Most drains finish within a few microseconds of the last chunk; spin
  // briefly before sleeping.
  for (int i = 0; i < 256; ++i) {
    if (completed_.load(std::memory_order_acquire) == published_) {
      break;
    }
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
  }
  if (completed_.load(std::memory_order_acquire) != published_) {
    std::unique_lock<std::mutex> lock(mutex_);
    drain_waiting_ = true;
    done_cv_.wait(lock, [this]() {
      return completed_.load(std::memory_order_acquire) == published_;
    });
    drain_waiting_ = false;
  }
  const uint64_t waited_ns = uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - start)
          .count());
  // [encode-nosync] The perf log's per-frame enc_wait_ms.
  rex::gpu::v10::GetPerfStats().ns_encode_wait.fetch_add(
      waited_ns, std::memory_order_relaxed);
  const uint64_t waited_us = waited_ns / 1000;
  stats_.drain_wait_us += waited_us;
  return waited_us;
}

void DeferredRenderEncoder::WorkerMain() {
  for (;;) {
    std::unique_ptr<Chunk> chunk;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (!stop_ && queue_.empty()) {
        worker_waiting_ = true;
        worker_idle_.store(true, std::memory_order_relaxed);
        work_cv_.wait(lock, [this]() { return stop_ || !queue_.empty(); });
        worker_waiting_ = false;
      }
      if (queue_.empty()) {
        return;
      }
      worker_idle_.store(false, std::memory_order_relaxed);
      chunk = std::move(queue_.front());
      queue_.pop_front();
    }
    Replay(*chunk);
    for (const NS::Object* object : chunk->retained) {
      const_cast<NS::Object*>(object)->release();
    }
    chunk->retained.clear();
    chunk->size = 0;
    chunk->draws = 0;
    bool notify_done = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      free_chunks_.push_back(std::move(chunk));
      completed_.fetch_add(1, std::memory_order_release);
      notify_done = drain_waiting_;
    }
    if (notify_done) {
      done_cv_.notify_one();
    }
  }
}

MTL::RenderCommandEncoder* DeferredRenderEncoder::Sync(SyncCaller caller) {
  if (deferred_) {
    if (xpass_) {
      ++stats_.xpass_sync_drains;
    }
    ++stats_.sync_drains[size_t(caller)];
    stats_.sync_wait_us[size_t(caller)] += Drain();
  }
  // Caller receives the raw MTL::RenderCommandEncoder* and may mutate any
  // render state directly; invalidate the pass cache so subsequent calls
  // through this wrapper never skip state.
  ResetPassState();
  return real_;
}

void DeferredRenderEncoder::release() {
  ResetPassState();
  if (xpass_) {
    return;  // The worker releases the encoder when it replays the end.
  }
  if (deferred_) {
    Drain();
  }
  if (real_) {
    real_->release();
    real_ = nullptr;
  }
}

void DeferredRenderEncoder::endEncoding() {
  ResetPassState();
  if (xpass_) {
    Record<EmptyArg>(Op::kEndEncoding);
    PublishChunk();
    open_kind_ = OpenKind::kNone;
    ended_undrained_ = true;
    return;
  }
  if (deferred_) {
    Record<EmptyArg>(Op::kEndEncoding);
    Drain();
    return;
  }
  real_->endEncoding();
}

void DeferredRenderEncoder::setLabel(NS::String* label) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setLabel(label);
    return;
  }
  Record<PtrArg>(Op::kSetLabel)->object = label;
  Retain(label);
}

void DeferredRenderEncoder::insertDebugSignpost(NS::String* string) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->insertDebugSignpost(string);
    return;
  }
  Record<PtrArg>(Op::kInsertDebugSignpost)->object = string;
  Retain(string);
}

void DeferredRenderEncoder::setRenderPipelineState(
    const MTL::RenderPipelineState* state) {
  if ((pass_state_.valid_mask & PassState::kRenderPipeline) &&
      pass_state_.render_pipeline == state) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.render_pipeline = state;
  pass_state_.valid_mask |= PassState::kRenderPipeline;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setRenderPipelineState(state);
    return;
  }
  Record<PtrArg>(Op::kSetRenderPipelineState)->object = state;
}

void DeferredRenderEncoder::setDepthStencilState(
    const MTL::DepthStencilState* state) {
  if ((pass_state_.valid_mask & PassState::kDepthStencil) &&
      pass_state_.depth_stencil == state) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.depth_stencil = state;
  pass_state_.valid_mask |= PassState::kDepthStencil;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setDepthStencilState(state);
    return;
  }
  Record<PtrArg>(Op::kSetDepthStencilState)->object = state;
}

void DeferredRenderEncoder::setStencilReferenceValue(uint32_t value) {
  if ((pass_state_.valid_mask & PassState::kStencilRef) &&
      pass_state_.stencil_ref_front == value &&
      pass_state_.stencil_ref_back == value) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.stencil_ref_front = value;
  pass_state_.stencil_ref_back = value;
  pass_state_.valid_mask |= PassState::kStencilRef;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setStencilReferenceValue(value);
    return;
  }
  Record<U32Arg>(Op::kSetStencilReferenceValue)->value = value;
}

void DeferredRenderEncoder::setStencilReferenceValues(uint32_t front,
                                                      uint32_t back) {
  if ((pass_state_.valid_mask & PassState::kStencilRef) &&
      pass_state_.stencil_ref_front == front &&
      pass_state_.stencil_ref_back == back) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.stencil_ref_front = front;
  pass_state_.stencil_ref_back = back;
  pass_state_.valid_mask |= PassState::kStencilRef;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setStencilReferenceValues(front, back);
    return;
  }
  *Record<StencilRefsArg>(Op::kSetStencilReferenceValues) =
      StencilRefsArg{front, back};
}

void DeferredRenderEncoder::setCullMode(MTL::CullMode mode) {
  if ((pass_state_.valid_mask & PassState::kCullMode) &&
      pass_state_.cull_mode == mode) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.cull_mode = mode;
  pass_state_.valid_mask |= PassState::kCullMode;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setCullMode(mode);
    return;
  }
  Record<U32Arg>(Op::kSetCullMode)->value = uint32_t(mode);
}

void DeferredRenderEncoder::setFrontFacingWinding(MTL::Winding winding) {
  if ((pass_state_.valid_mask & PassState::kFrontFacingWinding) &&
      pass_state_.front_facing_winding == winding) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.front_facing_winding = winding;
  pass_state_.valid_mask |= PassState::kFrontFacingWinding;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setFrontFacingWinding(winding);
    return;
  }
  Record<U32Arg>(Op::kSetFrontFacingWinding)->value = uint32_t(winding);
}

void DeferredRenderEncoder::setTriangleFillMode(MTL::TriangleFillMode mode) {
  if ((pass_state_.valid_mask & PassState::kTriangleFillMode) &&
      pass_state_.triangle_fill_mode == mode) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.triangle_fill_mode = mode;
  pass_state_.valid_mask |= PassState::kTriangleFillMode;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setTriangleFillMode(mode);
    return;
  }
  Record<U32Arg>(Op::kSetTriangleFillMode)->value = uint32_t(mode);
}

void DeferredRenderEncoder::setDepthClipMode(MTL::DepthClipMode mode) {
  if ((pass_state_.valid_mask & PassState::kDepthClipMode) &&
      pass_state_.depth_clip_mode == mode) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.depth_clip_mode = mode;
  pass_state_.valid_mask |= PassState::kDepthClipMode;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setDepthClipMode(mode);
    return;
  }
  Record<U32Arg>(Op::kSetDepthClipMode)->value = uint32_t(mode);
}

void DeferredRenderEncoder::setViewport(MTL::Viewport viewport) {
  if ((pass_state_.valid_mask & PassState::kViewport) &&
      std::memcmp(&pass_state_.viewport, &viewport, sizeof(MTL::Viewport)) ==
          0) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.viewport = viewport;
  pass_state_.valid_mask |= PassState::kViewport;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setViewport(viewport);
    return;
  }
  *Record<MTL::Viewport>(Op::kSetViewport) = viewport;
}

void DeferredRenderEncoder::setScissorRect(MTL::ScissorRect rect) {
  if ((pass_state_.valid_mask & PassState::kScissorRect) &&
      std::memcmp(&pass_state_.scissor_rect, &rect, sizeof(MTL::ScissorRect)) ==
          0) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.scissor_rect = rect;
  pass_state_.valid_mask |= PassState::kScissorRect;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setScissorRect(rect);
    return;
  }
  *Record<MTL::ScissorRect>(Op::kSetScissorRect) = rect;
}

void DeferredRenderEncoder::setBlendColor(float r, float g, float b, float a) {
  const float values[4] = {r, g, b, a};
  if ((pass_state_.valid_mask & PassState::kBlendColor) &&
      std::memcmp(pass_state_.blend_color, values, sizeof(values)) == 0) {
    ++stats_.redundant_state_skips;
    return;
  }
  std::memcpy(pass_state_.blend_color, values, sizeof(values));
  pass_state_.valid_mask |= PassState::kBlendColor;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setBlendColor(r, g, b, a);
    return;
  }
  *Record<FloatsArg>(Op::kSetBlendColor) = FloatsArg{{r, g, b, a}};
}

void DeferredRenderEncoder::setDepthBias(float bias, float slope,
                                         float clamp) {
  const float values[3] = {bias, slope, clamp};
  if ((pass_state_.valid_mask & PassState::kDepthBias) &&
      std::memcmp(pass_state_.depth_bias, values, sizeof(values)) == 0) {
    ++stats_.redundant_state_skips;
    return;
  }
  std::memcpy(pass_state_.depth_bias, values, sizeof(values));
  pass_state_.valid_mask |= PassState::kDepthBias;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setDepthBias(bias, slope, clamp);
    return;
  }
  *Record<FloatsArg>(Op::kSetDepthBias) = FloatsArg{{bias, slope, clamp, 0}};
}

void DeferredRenderEncoder::setVisibilityResultMode(
    MTL::VisibilityResultMode mode, NS::UInteger offset) {
  if ((pass_state_.valid_mask & PassState::kVisibilityResult) &&
      pass_state_.visibility_mode == mode &&
      pass_state_.visibility_offset == offset) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.visibility_mode = mode;
  pass_state_.visibility_offset = offset;
  pass_state_.valid_mask |= PassState::kVisibilityResult;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setVisibilityResultMode(mode, offset);
    return;
  }
  *Record<VisibilityArg>(Op::kSetVisibilityResultMode) =
      VisibilityArg{mode, offset};
}

void DeferredRenderEncoder::setTessellationFactorBuffer(
    const MTL::Buffer* buffer, NS::UInteger offset, NS::UInteger stride) {
  if ((pass_state_.valid_mask & PassState::kTessFactorBuffer) &&
      pass_state_.tess_factor_buffer == buffer &&
      pass_state_.tess_factor_offset == offset &&
      pass_state_.tess_factor_stride == stride) {
    ++stats_.redundant_state_skips;
    return;
  }
  pass_state_.tess_factor_buffer = buffer;
  pass_state_.tess_factor_offset = offset;
  pass_state_.tess_factor_stride = stride;
  pass_state_.valid_mask |= PassState::kTessFactorBuffer;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setTessellationFactorBuffer(buffer, offset, stride);
    return;
  }
  *Record<BufferArg>(Op::kSetTessellationFactorBuffer) =
      BufferArg{buffer, offset, stride};
  RetainBuffer(buffer);
}

void DeferredRenderEncoder::EmitBufferBind(BufferStage stage, Op bind_op,
                                           Op offset_op,
                                           const MTL::Buffer* buffer,
                                           NS::UInteger offset,
                                           NS::UInteger index) {
  const size_t s = size_t(stage);
  if (index < kMaxCachedBufferSlots) {
    const uint32_t bit = uint32_t(1) << index;
    if (pass_state_.buffer_valid_mask[s] & bit) {
      BufferSlotState& slot = pass_state_.buffers[s][index];
      if (slot.buffer == buffer) {
        if (!buffer || slot.offset == offset) {
          ++stats_.redundant_state_skips;
          return;
        }
        // Same non-null buffer with a new offset: emit lightweight offset update.
        slot.offset = offset;
        ++stats_.buffer_offset_upgrades;
        ++stats_.encoder_cmds_emitted;
        if (!deferred_) {
          switch (stage) {
            case BufferStage::kVertex:
              real_->setVertexBufferOffset(offset, index);
              break;
            case BufferStage::kFragment:
              real_->setFragmentBufferOffset(offset, index);
              break;
            case BufferStage::kObject:
              real_->setObjectBufferOffset(offset, index);
              break;
            case BufferStage::kMesh:
              real_->setMeshBufferOffset(offset, index);
              break;
            case BufferStage::kTile:
              real_->setTileBufferOffset(offset, index);
              break;
            case BufferStage::kCount:
              break;
          }
          return;
        }
        *Record<OffsetArg>(offset_op) = OffsetArg{offset, index};
        return;
      }
    }
    pass_state_.buffers[s][index] = BufferSlotState{buffer, buffer ? offset : 0};
    pass_state_.buffer_valid_mask[s] |= bit;
    pass_state_.inline_bytes_valid_mask[s] &= ~bit;
  }
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    switch (stage) {
      case BufferStage::kVertex:
        real_->setVertexBuffer(buffer, offset, index);
        break;
      case BufferStage::kFragment:
        real_->setFragmentBuffer(buffer, offset, index);
        break;
      case BufferStage::kObject:
        real_->setObjectBuffer(buffer, offset, index);
        break;
      case BufferStage::kMesh:
        real_->setMeshBuffer(buffer, offset, index);
        break;
      case BufferStage::kTile:
        real_->setTileBuffer(buffer, offset, index);
        break;
      case BufferStage::kCount:
        break;
    }
    return;
  }
  *Record<BufferArg>(bind_op) = BufferArg{buffer, offset, index};
  RetainBuffer(buffer);
}

void DeferredRenderEncoder::EmitBufferOffset(BufferStage stage, Op offset_op,
                                             NS::UInteger offset,
                                             NS::UInteger index) {
  const size_t s = size_t(stage);
  if (index < kMaxCachedBufferSlots) {
    const uint32_t bit = uint32_t(1) << index;
    if (pass_state_.buffer_valid_mask[s] & bit) {
      BufferSlotState& slot = pass_state_.buffers[s][index];
      if (slot.buffer != nullptr) {
        if (slot.offset == offset) {
          ++stats_.redundant_state_skips;
          return;
        }
        slot.offset = offset;
      }
    }
  }
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    switch (stage) {
      case BufferStage::kVertex:
        real_->setVertexBufferOffset(offset, index);
        break;
      case BufferStage::kFragment:
        real_->setFragmentBufferOffset(offset, index);
        break;
      case BufferStage::kObject:
        real_->setObjectBufferOffset(offset, index);
        break;
      case BufferStage::kMesh:
        real_->setMeshBufferOffset(offset, index);
        break;
      case BufferStage::kTile:
        real_->setTileBufferOffset(offset, index);
        break;
      case BufferStage::kCount:
        break;
    }
    return;
  }
  *Record<OffsetArg>(offset_op) = OffsetArg{offset, index};
}

void DeferredRenderEncoder::EmitInlineBytes(BufferStage stage, Op bytes_op,
                                            const void* bytes,
                                            NS::UInteger length,
                                            NS::UInteger index) {
  const size_t s = size_t(stage);
  if (index < kMaxCachedBufferSlots) {
    const uint32_t bit = uint32_t(1) << index;
    pass_state_.buffer_valid_mask[s] &= ~bit;
    if (length <= kMaxInlineBytesCache && (length == 0 || bytes != nullptr)) {
      if ((pass_state_.inline_bytes_valid_mask[s] & bit) &&
          inline_bytes_cache_) {
        const InlineBytesSlot& slot = inline_bytes_cache_->slots[s][index];
        if (slot.length == length &&
            (length == 0 || std::memcmp(slot.data, bytes, length) == 0)) {
          ++stats_.redundant_state_skips;
          return;
        }
      }
      if (!inline_bytes_cache_) {
        inline_bytes_cache_ = std::make_unique<InlineBytesCache>();
      }
      InlineBytesSlot& slot = inline_bytes_cache_->slots[s][index];
      slot.length = uint16_t(length);
      if (length) {
        std::memcpy(slot.data, bytes, length);
      }
      pass_state_.inline_bytes_valid_mask[s] |= bit;
    } else {
      pass_state_.inline_bytes_valid_mask[s] &= ~bit;
    }
  }
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    switch (stage) {
      case BufferStage::kVertex:
        real_->setVertexBytes(bytes, length, index);
        break;
      case BufferStage::kFragment:
        real_->setFragmentBytes(bytes, length, index);
        break;
      case BufferStage::kObject:
        real_->setObjectBytes(bytes, length, index);
        break;
      case BufferStage::kMesh:
        real_->setMeshBytes(bytes, length, index);
        break;
      case BufferStage::kTile:
        real_->setTileBytes(bytes, length, index);
        break;
      case BufferStage::kCount:
        break;
    }
    return;
  }
  auto* arg = Record<BytesArg>(bytes_op, length);
  arg->length = length;
  arg->index = index;
  if (length && bytes) {
    std::memcpy(reinterpret_cast<uint8_t*>(arg) + Align8(sizeof(BytesArg)),
                bytes, length);
  }
}

void DeferredRenderEncoder::EmitTextureBind(TextureStage stage, Op tex_op,
                                            const MTL::Texture* texture,
                                            NS::UInteger index) {
  const size_t s = size_t(stage);
  if (index < kMaxCachedTextureSlots) {
    const uint32_t bit = uint32_t(1) << index;
    if ((pass_state_.texture_valid_mask[s] & bit) &&
        pass_state_.textures[s][index] == texture) {
      ++stats_.redundant_state_skips;
      return;
    }
    pass_state_.textures[s][index] = texture;
    pass_state_.texture_valid_mask[s] |= bit;
  }
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    switch (stage) {
      case TextureStage::kVertex:
        real_->setVertexTexture(texture, index);
        break;
      case TextureStage::kFragment:
        real_->setFragmentTexture(texture, index);
        break;
      case TextureStage::kTile:
        real_->setTileTexture(texture, index);
        break;
      case TextureStage::kCount:
        break;
    }
    return;
  }
  *Record<TextureArg>(tex_op) = TextureArg{texture, index};
  if (texture) {
    Retain(texture);
  }
}

void DeferredRenderEncoder::EmitSamplerBind(SamplerStage stage, Op sampler_op,
                                            const MTL::SamplerState* sampler,
                                            NS::UInteger index) {
  const size_t s = size_t(stage);
  if (index < kMaxCachedSamplerSlots) {
    const uint16_t bit = uint16_t(1u << index);
    if ((pass_state_.sampler_valid_mask[s] & bit) &&
        pass_state_.samplers[s][index] == sampler) {
      ++stats_.redundant_state_skips;
      return;
    }
    pass_state_.samplers[s][index] = sampler;
    pass_state_.sampler_valid_mask[s] |= bit;
  }
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    switch (stage) {
      case SamplerStage::kVertex:
        real_->setVertexSamplerState(sampler, index);
        break;
      case SamplerStage::kFragment:
        real_->setFragmentSamplerState(sampler, index);
        break;
      case SamplerStage::kCount:
        break;
    }
    return;
  }
  *Record<SamplerArg>(sampler_op) = SamplerArg{sampler, index};
  if (sampler) {
    Retain(sampler);
  }
}

void DeferredRenderEncoder::setVertexBuffer(const MTL::Buffer* buffer,
                                            NS::UInteger offset,
                                            NS::UInteger index) {
  EmitBufferBind(BufferStage::kVertex, Op::kSetVertexBuffer,
                 Op::kSetVertexBufferOffset, buffer, offset, index);
}

void DeferredRenderEncoder::setFragmentBuffer(const MTL::Buffer* buffer,
                                              NS::UInteger offset,
                                              NS::UInteger index) {
  EmitBufferBind(BufferStage::kFragment, Op::kSetFragmentBuffer,
                 Op::kSetFragmentBufferOffset, buffer, offset, index);
}

void DeferredRenderEncoder::setObjectBuffer(const MTL::Buffer* buffer,
                                            NS::UInteger offset,
                                            NS::UInteger index) {
  EmitBufferBind(BufferStage::kObject, Op::kSetObjectBuffer,
                 Op::kSetObjectBufferOffset, buffer, offset, index);
}

void DeferredRenderEncoder::setMeshBuffer(const MTL::Buffer* buffer,
                                          NS::UInteger offset,
                                          NS::UInteger index) {
  EmitBufferBind(BufferStage::kMesh, Op::kSetMeshBuffer,
                 Op::kSetMeshBufferOffset, buffer, offset, index);
}

void DeferredRenderEncoder::setVertexBufferOffset(NS::UInteger offset,
                                                  NS::UInteger index) {
  EmitBufferOffset(BufferStage::kVertex, Op::kSetVertexBufferOffset, offset,
                   index);
}

void DeferredRenderEncoder::setFragmentBufferOffset(NS::UInteger offset,
                                                    NS::UInteger index) {
  EmitBufferOffset(BufferStage::kFragment, Op::kSetFragmentBufferOffset, offset,
                   index);
}

void DeferredRenderEncoder::setVertexAndFragmentBufferOffset(
    NS::UInteger offset, NS::UInteger index) {
  bool vertex_needed = true;
  bool fragment_needed = true;
  if (index < kMaxCachedBufferSlots) {
    const uint32_t bit = uint32_t(1) << index;
    constexpr size_t kV = size_t(BufferStage::kVertex);
    constexpr size_t kF = size_t(BufferStage::kFragment);
    if (pass_state_.buffer_valid_mask[kV] & bit) {
      BufferSlotState& vslot = pass_state_.buffers[kV][index];
      if (vslot.buffer != nullptr) {
        if (vslot.offset == offset) {
          vertex_needed = false;
        } else {
          vslot.offset = offset;
        }
      }
    }
    if (pass_state_.buffer_valid_mask[kF] & bit) {
      BufferSlotState& fslot = pass_state_.buffers[kF][index];
      if (fslot.buffer != nullptr) {
        if (fslot.offset == offset) {
          fragment_needed = false;
        } else {
          fslot.offset = offset;
        }
      }
    }
  }
  if (!vertex_needed && !fragment_needed) {
    stats_.redundant_state_skips += 2;
    return;
  }
  if (!vertex_needed) {
    ++stats_.redundant_state_skips;
    ++stats_.encoder_cmds_emitted;
    if (!deferred_) {
      real_->setFragmentBufferOffset(offset, index);
      return;
    }
    *Record<OffsetArg>(Op::kSetFragmentBufferOffset) = OffsetArg{offset, index};
    return;
  }
  if (!fragment_needed) {
    ++stats_.redundant_state_skips;
    ++stats_.encoder_cmds_emitted;
    if (!deferred_) {
      real_->setVertexBufferOffset(offset, index);
      return;
    }
    *Record<OffsetArg>(Op::kSetVertexBufferOffset) = OffsetArg{offset, index};
    return;
  }
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->setVertexBufferOffset(offset, index);
    real_->setFragmentBufferOffset(offset, index);
    return;
  }
  *Record<OffsetArg>(Op::kSetVertexAndFragmentBufferOffset) =
      OffsetArg{offset, index};
}

void DeferredRenderEncoder::setObjectBufferOffset(NS::UInteger offset,
                                                  NS::UInteger index) {
  EmitBufferOffset(BufferStage::kObject, Op::kSetObjectBufferOffset, offset,
                   index);
}

void DeferredRenderEncoder::setMeshBufferOffset(NS::UInteger offset,
                                                NS::UInteger index) {
  EmitBufferOffset(BufferStage::kMesh, Op::kSetMeshBufferOffset, offset, index);
}

void DeferredRenderEncoder::setVertexBytes(const void* bytes,
                                           NS::UInteger length,
                                           NS::UInteger index) {
  EmitInlineBytes(BufferStage::kVertex, Op::kSetVertexBytes, bytes, length,
                  index);
}

void DeferredRenderEncoder::setObjectBytes(const void* bytes,
                                           NS::UInteger length,
                                           NS::UInteger index) {
  EmitInlineBytes(BufferStage::kObject, Op::kSetObjectBytes, bytes, length,
                  index);
}

void DeferredRenderEncoder::setMeshBytes(const void* bytes, NS::UInteger length,
                                         NS::UInteger index) {
  EmitInlineBytes(BufferStage::kMesh, Op::kSetMeshBytes, bytes, length, index);
}

void DeferredRenderEncoder::setFragmentBytes(const void* bytes,
                                             NS::UInteger length,
                                             NS::UInteger index) {
  EmitInlineBytes(BufferStage::kFragment, Op::kSetFragmentBytes, bytes, length,
                  index);
}

void DeferredRenderEncoder::setTileBytes(const void* bytes, NS::UInteger length,
                                         NS::UInteger index) {
  EmitInlineBytes(BufferStage::kTile, Op::kSetTileBytes, bytes, length, index);
}

void DeferredRenderEncoder::setTileBuffer(const MTL::Buffer* buffer,
                                          NS::UInteger offset,
                                          NS::UInteger index) {
  EmitBufferBind(BufferStage::kTile, Op::kSetTileBuffer,
                 Op::kSetTileBufferOffset, buffer, offset, index);
}

void DeferredRenderEncoder::setTileBufferOffset(NS::UInteger offset,
                                                NS::UInteger index) {
  EmitBufferOffset(BufferStage::kTile, Op::kSetTileBufferOffset, offset, index);
}

void DeferredRenderEncoder::setVertexTexture(const MTL::Texture* texture,
                                             NS::UInteger index) {
  EmitTextureBind(TextureStage::kVertex, Op::kSetVertexTexture, texture, index);
}

void DeferredRenderEncoder::setFragmentTexture(const MTL::Texture* texture,
                                               NS::UInteger index) {
  EmitTextureBind(TextureStage::kFragment, Op::kSetFragmentTexture, texture,
                  index);
}

void DeferredRenderEncoder::setTileTexture(const MTL::Texture* texture,
                                           NS::UInteger index) {
  EmitTextureBind(TextureStage::kTile, Op::kSetTileTexture, texture, index);
}

void DeferredRenderEncoder::setVertexSamplerState(
    const MTL::SamplerState* sampler, NS::UInteger index) {
  EmitSamplerBind(SamplerStage::kVertex, Op::kSetVertexSamplerState, sampler,
                  index);
}

void DeferredRenderEncoder::setFragmentSamplerState(
    const MTL::SamplerState* sampler, NS::UInteger index) {
  EmitSamplerBind(SamplerStage::kFragment, Op::kSetFragmentSamplerState,
                  sampler, index);
}

void DeferredRenderEncoder::dispatchThreadsPerTileDivided(uint32_t x_divisor) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    const NS::UInteger w = real_->tileWidth();
    const NS::UInteger h = real_->tileHeight();
    if (!x_divisor || !w || !h || w % x_divisor) {
      tile_dispatch_failures_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    real_->dispatchThreadsPerTile(MTL::Size::Make(w / x_divisor, h, 1));
    return;
  }
  Record<U32Arg>(Op::kDispatchThreadsPerTileDivided)->value = x_divisor;
}

void DeferredRenderEncoder::useResource(const MTL::Resource* resource,
                                        MTL::ResourceUsage usage,
                                        MTL::RenderStages stages) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->useResource(resource, usage, stages);
    return;
  }
  *Record<ResourceArg>(Op::kUseResource) = ResourceArg{resource, usage, stages};
  Retain(resource);
}

void DeferredRenderEncoder::useResources(
    const MTL::Resource* const resources[], NS::UInteger count,
    MTL::ResourceUsage usage, MTL::RenderStages stages) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->useResources(resources, count, usage, stages);
    return;
  }
  const size_t list_bytes = sizeof(const MTL::Resource*) * count;
  auto* arg = Record<ResourcesArg>(Op::kUseResources, list_bytes);
  *arg = ResourcesArg{count, usage, stages};
  std::memcpy(reinterpret_cast<uint8_t*>(arg) + Align8(sizeof(ResourcesArg)),
              resources, list_bytes);
  for (NS::UInteger i = 0; i < count; ++i) {
    Retain(resources[i]);
  }
}

void DeferredRenderEncoder::useHeap(const MTL::Heap* heap) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->useHeap(heap);
    return;
  }
  Record<PtrArg>(Op::kUseHeap)->object = heap;
  Retain(heap);
}

void DeferredRenderEncoder::memoryBarrier(MTL::BarrierScope scope,
                                          MTL::RenderStages after,
                                          MTL::RenderStages before) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->memoryBarrier(scope, after, before);
    return;
  }
  *Record<BarrierArg>(Op::kMemoryBarrier) = BarrierArg{scope, after, before};
}

void DeferredRenderEncoder::waitForFence(const MTL::Fence* fence,
                                         MTL::RenderStages stages) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->waitForFence(fence, stages);
    return;
  }
  *Record<FenceArg>(Op::kWaitForFence) = FenceArg{fence, stages};
}

void DeferredRenderEncoder::updateFence(const MTL::Fence* fence,
                                        MTL::RenderStages stages) {
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->updateFence(fence, stages);
    return;
  }
  *Record<FenceArg>(Op::kUpdateFence) = FenceArg{fence, stages};
}

#define REX_DEFERRED_DRAW_DONE()                                    \
  if (++current_->draws >= kChunkDraws ||                           \
      current_->size >= kChunkBytes) {                              \
    PublishChunk();                                                 \
  }

void DeferredRenderEncoder::drawPrimitives(MTL::PrimitiveType type,
                                           NS::UInteger start,
                                           NS::UInteger count,
                                           NS::UInteger instances) {
  ++stats_.draw_calls;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->drawPrimitives(type, start, count, instances);
    return;
  }
  *Record<DrawArg>(Op::kDrawPrimitives) = DrawArg{type, start, count, instances};
  REX_DEFERRED_DRAW_DONE()
}

void DeferredRenderEncoder::drawIndexedPrimitives(
    MTL::PrimitiveType type, NS::UInteger count, MTL::IndexType index_type,
    const MTL::Buffer* index_buffer, NS::UInteger index_offset) {
  ++stats_.draw_calls;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->drawIndexedPrimitives(type, count, index_type, index_buffer,
                                 index_offset);
    return;
  }
  *Record<DrawIndexedArg>(Op::kDrawIndexedPrimitives) = DrawIndexedArg{
      type, count, index_type, index_buffer, index_offset, 1, 0, 0};
  RetainBuffer(index_buffer);
  REX_DEFERRED_DRAW_DONE()
}

void DeferredRenderEncoder::drawIndexedPrimitives(
    MTL::PrimitiveType type, NS::UInteger count, MTL::IndexType index_type,
    const MTL::Buffer* index_buffer, NS::UInteger index_offset,
    NS::UInteger instances, NS::Integer base_vertex,
    NS::UInteger base_instance) {
  ++stats_.draw_calls;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->drawIndexedPrimitives(type, count, index_type, index_buffer,
                                 index_offset, instances, base_vertex,
                                 base_instance);
    return;
  }
  *Record<DrawIndexedArg>(Op::kDrawIndexedPrimitivesFull) =
      DrawIndexedArg{type,      count,       index_type,  index_buffer,
                     index_offset, instances, base_vertex, base_instance};
  RetainBuffer(index_buffer);
  REX_DEFERRED_DRAW_DONE()
}

void DeferredRenderEncoder::drawPatches(NS::UInteger control_points,
                                        NS::UInteger patch_start,
                                        NS::UInteger patch_count,
                                        const MTL::Buffer* index_buffer,
                                        NS::UInteger index_offset,
                                        NS::UInteger instances,
                                        NS::UInteger base_instance) {
  ++stats_.draw_calls;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->drawPatches(control_points, patch_start, patch_count, index_buffer,
                       index_offset, instances, base_instance);
    return;
  }
  *Record<PatchesArg>(Op::kDrawPatches) =
      PatchesArg{control_points, patch_start, patch_count, index_buffer,
                 index_offset,   instances,   base_instance};
  RetainBuffer(index_buffer);
  REX_DEFERRED_DRAW_DONE()
}

void DeferredRenderEncoder::drawMeshThreadgroups(MTL::Size groups,
                                                 MTL::Size object_threads,
                                                 MTL::Size mesh_threads) {
  ++stats_.draw_calls;
  ++stats_.encoder_cmds_emitted;
  if (!deferred_) {
    real_->drawMeshThreadgroups(groups, object_threads, mesh_threads);
    return;
  }
  *Record<MeshArg>(Op::kDrawMeshThreadgroups) =
      MeshArg{groups, object_threads, mesh_threads};
  REX_DEFERRED_DRAW_DONE()
}

void DeferredRenderEncoder::IRDrawPrimitives(MTL::PrimitiveType type,
                                             uint64_t start, uint64_t count) {
  // Route Metal shader converter draw parameters through setVertexBytes so
  // slot state stays coherent and repeated draw/index-type constants are
  // deduplicated across consecutive draws in the same render pass.
  IRRuntimeDrawParams dp = {};
  dp.draw = IRRuntimeDrawArgument{uint32_t(count), 1u, uint32_t(start), 0u};
  setVertexBytes(&dp, sizeof(IRRuntimeDrawParams),
                 NS::UInteger(kIRArgumentBufferDrawArgumentsBindPoint));
  setVertexBytes(&kIRNonIndexedDraw, sizeof(uint16_t),
                 NS::UInteger(kIRArgumentBufferUniformsBindPoint));
  drawPrimitives(type, NS::UInteger(start), NS::UInteger(count),
                 NS::UInteger(1));
}

void DeferredRenderEncoder::IRDrawIndexedPrimitives(
    MTL::PrimitiveType type, uint64_t count, MTL::IndexType index_type,
    const MTL::Buffer* index_buffer, uint64_t index_offset,
    uint64_t instances, int64_t base_vertex, uint64_t base_instance) {
  IRRuntimeDrawParams dp = {};
  dp.drawIndexed = IRRuntimeDrawIndexedArgument{
      uint32_t(count), uint32_t(instances), uint32_t(index_offset),
      int32_t(base_vertex), uint32_t(base_instance)};
  const uint16_t ir_index_type = uint16_t(index_type) + 1u;
  setVertexBytes(&dp, sizeof(IRRuntimeDrawParams),
                 NS::UInteger(kIRArgumentBufferDrawArgumentsBindPoint));
  setVertexBytes(&ir_index_type, sizeof(uint16_t),
                 NS::UInteger(kIRArgumentBufferUniformsBindPoint));
  drawIndexedPrimitives(type, NS::UInteger(count), index_type, index_buffer,
                        NS::UInteger(index_offset), NS::UInteger(instances),
                        NS::Integer(base_vertex), NS::UInteger(base_instance));
}

#undef REX_DEFERRED_DRAW_DONE

void DeferredRenderEncoder::computeSetLabel(NS::String* label) {
  Record<PtrArg>(Op::kComputeSetLabel)->object = label;
  Retain(label);
}

void DeferredRenderEncoder::computePushDebugGroup(NS::String* string) {
  Record<PtrArg>(Op::kComputePushDebugGroup)->object = string;
  Retain(string);
}

void DeferredRenderEncoder::computePopDebugGroup() {
  Record<EmptyArg>(Op::kComputePopDebugGroup);
}

void DeferredRenderEncoder::computeSetComputePipelineState(
    const MTL::ComputePipelineState* state) {
  if (compute_state_.pipeline == state) {
    ++stats_.redundant_state_skips;
    return;
  }
  compute_state_.pipeline = state;
  Record<PtrArg>(Op::kComputeSetPipelineState)->object = state;
  Retain(state);
}

void DeferredRenderEncoder::computeSetBuffer(const MTL::Buffer* buffer,
                                             NS::UInteger offset,
                                             NS::UInteger index) {
  if (index < kMaxCachedBufferSlots) {
    const uint32_t bit = uint32_t(1) << index;
    BufferSlotState& slot = compute_state_.buffers[index];
    if ((compute_state_.buffer_valid_mask & bit) && slot.buffer == buffer) {
      if (!buffer || slot.offset == offset) {
        ++stats_.redundant_state_skips;
        return;
      }
      // Same non-null buffer with a new offset: emit lightweight offset update.
      slot.offset = offset;
      ++stats_.buffer_offset_upgrades;
      *Record<OffsetArg>(Op::kComputeSetBufferOffset) =
          OffsetArg{offset, index};
      return;
    }
    slot = BufferSlotState{buffer, buffer ? offset : 0};
    compute_state_.buffer_valid_mask |= bit;
  }
  *Record<BufferArg>(Op::kComputeSetBuffer) = BufferArg{buffer, offset, index};
  RetainBuffer(buffer);
}

void DeferredRenderEncoder::computeSetBytes(const void* bytes,
                                            NS::UInteger length,
                                            NS::UInteger index) {
  if (index < kMaxCachedBufferSlots) {
    compute_state_.buffer_valid_mask &= ~(uint32_t(1) << index);
  }
  auto* arg = Record<BytesArg>(Op::kComputeSetBytes, length);
  arg->length = length;
  arg->index = index;
  if (length) {
    std::memcpy(reinterpret_cast<uint8_t*>(arg) + Align8(sizeof(BytesArg)),
                bytes, length);
  }
}

void DeferredRenderEncoder::computeSetTexture(const MTL::Texture* texture,
                                              NS::UInteger index) {
  if (index < kMaxCachedTextureSlots) {
    const uint32_t bit = uint32_t(1) << index;
    if ((compute_state_.texture_valid_mask & bit) &&
        compute_state_.textures[index] == texture) {
      ++stats_.redundant_state_skips;
      return;
    }
    compute_state_.textures[index] = texture;
    compute_state_.texture_valid_mask |= bit;
  }
  *Record<TextureArg>(Op::kComputeSetTexture) = TextureArg{texture, index};
  Retain(texture);
}

void DeferredRenderEncoder::computeUseResource(const MTL::Resource* resource,
                                               MTL::ResourceUsage usage) {
  *Record<ComputeUseResourceArg>(Op::kComputeUseResource) =
      ComputeUseResourceArg{resource, usage};
  Retain(resource);
}

void DeferredRenderEncoder::computeMemoryBarrier(MTL::BarrierScope scope) {
  Record<U32Arg>(Op::kComputeMemoryBarrier)->value = uint32_t(scope);
}

void DeferredRenderEncoder::computeWaitForFence(const MTL::Fence* fence) {
  Record<PtrArg>(Op::kComputeWaitForFence)->object = fence;
  Retain(fence);
}

void DeferredRenderEncoder::computeUpdateFence(const MTL::Fence* fence) {
  Record<PtrArg>(Op::kComputeUpdateFence)->object = fence;
  Retain(fence);
}

void DeferredRenderEncoder::computeDispatchThreadgroups(
    MTL::Size threadgroups, MTL::Size threads_per_group) {
  *Record<ComputeDispatchArg>(Op::kComputeDispatchThreadgroups) =
      ComputeDispatchArg{threadgroups, threads_per_group};
  if (current_->size >= kChunkBytes) {
    PublishChunk();
  }
}

void DeferredRenderEncoder::computeEndEncoding() {
  ResetPassState();
  Record<EmptyArg>(Op::kEndCompute);
  open_kind_ = OpenKind::kNone;
  ended_undrained_ = true;
  if (worker_idle_.load(std::memory_order_relaxed) ||
      current_->size >= kChunkBytes) {
    PublishChunk();
  }
}

void DeferredRenderEncoder::blitSetLabel(NS::String* label) {
  Record<PtrArg>(Op::kBlitSetLabel)->object = label;
  Retain(label);
}

void DeferredRenderEncoder::blitCopyFromBuffer(
    const MTL::Buffer* source_buffer, NS::UInteger source_offset,
    const MTL::Buffer* destination_buffer, NS::UInteger destination_offset,
    NS::UInteger size) {
  *Record<BlitCopyBufferArg>(Op::kBlitCopyBufferToBuffer) = BlitCopyBufferArg{
      source_buffer, source_offset, destination_buffer, destination_offset,
      size};
  RetainBuffer(source_buffer);
  RetainBuffer(destination_buffer);
  if (current_->size >= kChunkBytes) {
    PublishChunk();
  }
}

void DeferredRenderEncoder::blitCopyFromBuffer(
    const MTL::Buffer* source_buffer, NS::UInteger source_offset,
    NS::UInteger source_bytes_per_row, NS::UInteger source_bytes_per_image,
    MTL::Size source_size, const MTL::Texture* destination_texture,
    NS::UInteger destination_slice, NS::UInteger destination_level,
    MTL::Origin destination_origin) {
  *Record<BlitCopyBufferToTextureArg>(Op::kBlitCopyBufferToTexture) =
      BlitCopyBufferToTextureArg{source_buffer,
                                 source_offset,
                                 source_bytes_per_row,
                                 source_bytes_per_image,
                                 source_size,
                                 destination_texture,
                                 destination_slice,
                                 destination_level,
                                 destination_origin};
  RetainBuffer(source_buffer);
  Retain(destination_texture);
  if (current_->size >= kChunkBytes) {
    PublishChunk();
  }
}

void DeferredRenderEncoder::blitCopyFromTexture(
    const MTL::Texture* source_texture, NS::UInteger source_slice,
    NS::UInteger source_level, MTL::Origin source_origin, MTL::Size source_size,
    const MTL::Texture* destination_texture, NS::UInteger destination_slice,
    NS::UInteger destination_level, MTL::Origin destination_origin) {
  *Record<BlitCopyTextureArg>(Op::kBlitCopyTextureToTexture) =
      BlitCopyTextureArg{source_texture,    source_slice,       source_level,
                         source_origin,     source_size,        destination_texture,
                         destination_slice, destination_level,  destination_origin};
  Retain(source_texture);
  Retain(destination_texture);
  if (current_->size >= kChunkBytes) {
    PublishChunk();
  }
}

void DeferredRenderEncoder::blitCopyFromTexture(
    const MTL::Texture* source_texture,
    const MTL::Texture* destination_texture) {
  *Record<BlitCopyTextureWholeArg>(Op::kBlitCopyTextureWhole) =
      BlitCopyTextureWholeArg{source_texture, destination_texture};
  Retain(source_texture);
  Retain(destination_texture);
  if (current_->size >= kChunkBytes) {
    PublishChunk();
  }
}

void DeferredRenderEncoder::blitWaitForFence(const MTL::Fence* fence) {
  Record<PtrArg>(Op::kBlitWaitForFence)->object = fence;
  Retain(fence);
}

void DeferredRenderEncoder::blitUpdateFence(const MTL::Fence* fence) {
  Record<PtrArg>(Op::kBlitUpdateFence)->object = fence;
  Retain(fence);
}

void DeferredRenderEncoder::blitEndEncoding() {
  Record<EmptyArg>(Op::kEndBlit);
  open_kind_ = OpenKind::kNone;
  ended_undrained_ = true;
  if (worker_idle_.load(std::memory_order_relaxed) ||
      current_->size >= kChunkBytes) {
    PublishChunk();
  }
}

void DeferredRenderEncoder::Replay(Chunk& chunk) {
  MTL::RenderCommandEncoder* enc = real_;
  MTL::ComputeCommandEncoder* comp = real_compute_;
  MTL::BlitCommandEncoder* blit = real_blit_;
  const uint8_t* at = chunk.data.get();
  const uint8_t* end = at + chunk.size;
  while (at < end) {
    const auto* header = reinterpret_cast<const Header*>(at);
    const uint8_t* payload = at + sizeof(Header);
    at += header->size;
    auto arg = [payload](auto* type_tag) {
      return reinterpret_cast<const std::remove_pointer_t<decltype(type_tag)>*>(
          payload);
    };
    const Op op = Op(header->op);
    if (op <= Op::kDispatchThreadsPerTileDivided && op != Op::kBegin && !enc) {
      continue;  // Render encoder creation failed; drop the pass.
    }
    if (op > Op::kBeginCompute && op <= Op::kEndCompute && !comp) {
      continue;  // Compute encoder creation failed; drop the pass.
    }
    if (op > Op::kBeginBlit && op <= Op::kEndBlit && !blit) {
      continue;  // Blit encoder creation failed; drop the pass.
    }
    switch (op) {
      case Op::kBegin: {
        const BeginArg* a = arg((BeginArg*)nullptr);
        NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
        real_ = a->cmd->renderCommandEncoder(a->desc);
        if (real_) {
          real_->retain();
        } else {
          REXLOG_ERROR("encode thread: renderCommandEncoder failed");
        }
        enc = real_;
        pool->release();
        break;
      }
      case Op::kSetLabel:
        enc->setLabel(static_cast<NS::String*>(const_cast<void*>(
            arg((PtrArg*)nullptr)->object)));
        break;
      case Op::kInsertDebugSignpost:
        enc->insertDebugSignpost(static_cast<NS::String*>(
            const_cast<void*>(arg((PtrArg*)nullptr)->object)));
        break;
      case Op::kSetRenderPipelineState:
        enc->setRenderPipelineState(static_cast<const MTL::RenderPipelineState*>(
            arg((PtrArg*)nullptr)->object));
        break;
      case Op::kSetDepthStencilState:
        enc->setDepthStencilState(static_cast<const MTL::DepthStencilState*>(
            arg((PtrArg*)nullptr)->object));
        break;
      case Op::kSetStencilReferenceValue:
        enc->setStencilReferenceValue(arg((U32Arg*)nullptr)->value);
        break;
      case Op::kSetStencilReferenceValues: {
        const StencilRefsArg* a = arg((StencilRefsArg*)nullptr);
        enc->setStencilReferenceValues(a->front, a->back);
        break;
      }
      case Op::kSetCullMode:
        enc->setCullMode(MTL::CullMode(arg((U32Arg*)nullptr)->value));
        break;
      case Op::kSetFrontFacingWinding:
        enc->setFrontFacingWinding(MTL::Winding(arg((U32Arg*)nullptr)->value));
        break;
      case Op::kSetTriangleFillMode:
        enc->setTriangleFillMode(
            MTL::TriangleFillMode(arg((U32Arg*)nullptr)->value));
        break;
      case Op::kSetDepthClipMode:
        enc->setDepthClipMode(MTL::DepthClipMode(arg((U32Arg*)nullptr)->value));
        break;
      case Op::kSetViewport:
        enc->setViewport(*arg((MTL::Viewport*)nullptr));
        break;
      case Op::kSetScissorRect:
        enc->setScissorRect(*arg((MTL::ScissorRect*)nullptr));
        break;
      case Op::kSetBlendColor: {
        const FloatsArg* a = arg((FloatsArg*)nullptr);
        enc->setBlendColor(a->v[0], a->v[1], a->v[2], a->v[3]);
        break;
      }
      case Op::kSetDepthBias: {
        const FloatsArg* a = arg((FloatsArg*)nullptr);
        enc->setDepthBias(a->v[0], a->v[1], a->v[2]);
        break;
      }
      case Op::kSetVisibilityResultMode: {
        const VisibilityArg* a = arg((VisibilityArg*)nullptr);
        enc->setVisibilityResultMode(a->mode, a->offset);
        break;
      }
      case Op::kSetTessellationFactorBuffer: {
        const BufferArg* a = arg((BufferArg*)nullptr);
        enc->setTessellationFactorBuffer(a->buffer, a->offset, a->index);
        break;
      }
      case Op::kSetVertexBuffer: {
        const BufferArg* a = arg((BufferArg*)nullptr);
        enc->setVertexBuffer(a->buffer, a->offset, a->index);
        break;
      }
      case Op::kSetFragmentBuffer: {
        const BufferArg* a = arg((BufferArg*)nullptr);
        enc->setFragmentBuffer(a->buffer, a->offset, a->index);
        break;
      }
      case Op::kSetObjectBuffer: {
        const BufferArg* a = arg((BufferArg*)nullptr);
        enc->setObjectBuffer(a->buffer, a->offset, a->index);
        break;
      }
      case Op::kSetMeshBuffer: {
        const BufferArg* a = arg((BufferArg*)nullptr);
        enc->setMeshBuffer(a->buffer, a->offset, a->index);
        break;
      }
      case Op::kSetVertexBufferOffset: {
        const OffsetArg* a = arg((OffsetArg*)nullptr);
        enc->setVertexBufferOffset(a->offset, a->index);
        break;
      }
      case Op::kSetFragmentBufferOffset: {
        const OffsetArg* a = arg((OffsetArg*)nullptr);
        enc->setFragmentBufferOffset(a->offset, a->index);
        break;
      }
      case Op::kSetVertexAndFragmentBufferOffset: {
        const OffsetArg* a = arg((OffsetArg*)nullptr);
        enc->setVertexBufferOffset(a->offset, a->index);
        enc->setFragmentBufferOffset(a->offset, a->index);
        break;
      }
      case Op::kSetObjectBufferOffset: {
        const OffsetArg* a = arg((OffsetArg*)nullptr);
        enc->setObjectBufferOffset(a->offset, a->index);
        break;
      }
      case Op::kSetMeshBufferOffset: {
        const OffsetArg* a = arg((OffsetArg*)nullptr);
        enc->setMeshBufferOffset(a->offset, a->index);
        break;
      }
      case Op::kSetVertexBytes:
      case Op::kSetObjectBytes:
      case Op::kSetMeshBytes: {
        const BytesArg* a = arg((BytesArg*)nullptr);
        const void* bytes = payload + Align8(sizeof(BytesArg));
        if (Op(header->op) == Op::kSetVertexBytes) {
          enc->setVertexBytes(bytes, a->length, a->index);
        } else if (Op(header->op) == Op::kSetObjectBytes) {
          enc->setObjectBytes(bytes, a->length, a->index);
        } else {
          enc->setMeshBytes(bytes, a->length, a->index);
        }
        break;
      }
      case Op::kUseResource: {
        const ResourceArg* a = arg((ResourceArg*)nullptr);
        enc->useResource(a->resource, a->usage, a->stages);
        break;
      }
      case Op::kUseResources: {
        const ResourcesArg* a = arg((ResourcesArg*)nullptr);
        enc->useResources(reinterpret_cast<const MTL::Resource* const*>(
                              payload + Align8(sizeof(ResourcesArg))),
                          a->count, a->usage, a->stages);
        break;
      }
      case Op::kUseHeap:
        enc->useHeap(
            static_cast<const MTL::Heap*>(arg((PtrArg*)nullptr)->object));
        break;
      case Op::kMemoryBarrier: {
        const BarrierArg* a = arg((BarrierArg*)nullptr);
        enc->memoryBarrier(a->scope, a->after, a->before);
        break;
      }
      case Op::kWaitForFence: {
        const FenceArg* a = arg((FenceArg*)nullptr);
        enc->waitForFence(a->fence, a->stages);
        break;
      }
      case Op::kUpdateFence: {
        const FenceArg* a = arg((FenceArg*)nullptr);
        enc->updateFence(a->fence, a->stages);
        break;
      }
      case Op::kDrawPrimitives: {
        const DrawArg* a = arg((DrawArg*)nullptr);
        enc->drawPrimitives(a->type, a->start, a->count, a->instances);
        break;
      }
      case Op::kDrawIndexedPrimitives: {
        const DrawIndexedArg* a = arg((DrawIndexedArg*)nullptr);
        enc->drawIndexedPrimitives(a->type, a->count, a->index_type,
                                   a->index_buffer, a->index_offset);
        break;
      }
      case Op::kDrawIndexedPrimitivesFull: {
        const DrawIndexedArg* a = arg((DrawIndexedArg*)nullptr);
        enc->drawIndexedPrimitives(a->type, a->count, a->index_type,
                                   a->index_buffer, a->index_offset,
                                   a->instances, a->base_vertex,
                                   a->base_instance);
        break;
      }
      case Op::kDrawPatches: {
        const PatchesArg* a = arg((PatchesArg*)nullptr);
        enc->drawPatches(a->control_points, a->patch_start, a->patch_count,
                         a->index_buffer, a->index_offset, a->instances,
                         a->base_instance);
        break;
      }
      case Op::kDrawMeshThreadgroups: {
        const MeshArg* a = arg((MeshArg*)nullptr);
        enc->drawMeshThreadgroups(a->groups, a->object_threads,
                                  a->mesh_threads);
        break;
      }
      case Op::kSetFragmentBytes:
      case Op::kSetTileBytes: {
        const BytesArg* a = arg((BytesArg*)nullptr);
        const void* bytes = payload + Align8(sizeof(BytesArg));
        if (Op(header->op) == Op::kSetFragmentBytes) {
          enc->setFragmentBytes(bytes, a->length, a->index);
        } else {
          enc->setTileBytes(bytes, a->length, a->index);
        }
        break;
      }
      case Op::kSetTileBuffer: {
        const BufferArg* a = arg((BufferArg*)nullptr);
        enc->setTileBuffer(a->buffer, a->offset, a->index);
        break;
      }
      case Op::kSetTileBufferOffset: {
        const OffsetArg* a = arg((OffsetArg*)nullptr);
        enc->setTileBufferOffset(a->offset, a->index);
        break;
      }
      case Op::kSetVertexTexture: {
        const TextureArg* a = arg((TextureArg*)nullptr);
        enc->setVertexTexture(a->texture, a->index);
        break;
      }
      case Op::kSetFragmentTexture: {
        const TextureArg* a = arg((TextureArg*)nullptr);
        enc->setFragmentTexture(a->texture, a->index);
        break;
      }
      case Op::kSetTileTexture: {
        const TextureArg* a = arg((TextureArg*)nullptr);
        enc->setTileTexture(a->texture, a->index);
        break;
      }
      case Op::kSetVertexSamplerState: {
        const SamplerArg* a = arg((SamplerArg*)nullptr);
        enc->setVertexSamplerState(a->sampler, a->index);
        break;
      }
      case Op::kSetFragmentSamplerState: {
        const SamplerArg* a = arg((SamplerArg*)nullptr);
        enc->setFragmentSamplerState(a->sampler, a->index);
        break;
      }
      case Op::kDispatchThreadsPerTileDivided: {
        const uint32_t div = arg((U32Arg*)nullptr)->value;
        const NS::UInteger w = enc->tileWidth();
        const NS::UInteger h = enc->tileHeight();
        if (!div || !w || !h || w % div) {
          tile_dispatch_failures_.fetch_add(1, std::memory_order_relaxed);
          REXLOG_ERROR(
              "encode thread: tile dispatch dropped (tile {}x{}, divisor {})",
              w, h, div);
          break;
        }
        enc->dispatchThreadsPerTile(MTL::Size::Make(w / div, h, 1));
        break;
      }
      case Op::kEndEncoding:
        enc->endEncoding();
        if (xpass_) {
          enc->release();
          real_ = nullptr;
          enc = nullptr;
        }
        break;
      case Op::kEncodeWaitEvent: {
        const WaitEventArg* a = arg((WaitEventArg*)nullptr);
        a->cmd->encodeWait(a->event, a->value);
        break;
      }
      case Op::kBeginCompute: {
        const BeginCmdArg* a = arg((BeginCmdArg*)nullptr);
        NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
        real_compute_ = a->cmd->computeCommandEncoder();
        if (real_compute_) {
          real_compute_->retain();
        } else {
          REXLOG_ERROR("encode thread: computeCommandEncoder failed");
        }
        comp = real_compute_;
        pool->release();
        break;
      }
      case Op::kComputeSetLabel:
        comp->setLabel(static_cast<NS::String*>(
            const_cast<void*>(arg((PtrArg*)nullptr)->object)));
        break;
      case Op::kComputePushDebugGroup:
        comp->pushDebugGroup(static_cast<NS::String*>(
            const_cast<void*>(arg((PtrArg*)nullptr)->object)));
        break;
      case Op::kComputePopDebugGroup:
        comp->popDebugGroup();
        break;
      case Op::kComputeSetPipelineState:
        comp->setComputePipelineState(
            static_cast<const MTL::ComputePipelineState*>(
                arg((PtrArg*)nullptr)->object));
        break;
      case Op::kComputeSetBuffer: {
        const BufferArg* a = arg((BufferArg*)nullptr);
        comp->setBuffer(a->buffer, a->offset, a->index);
        break;
      }
      case Op::kComputeSetBufferOffset: {
        const OffsetArg* a = arg((OffsetArg*)nullptr);
        comp->setBufferOffset(a->offset, a->index);
        break;
      }
      case Op::kComputeSetBytes: {
        const BytesArg* a = arg((BytesArg*)nullptr);
        const void* bytes = payload + Align8(sizeof(BytesArg));
        comp->setBytes(bytes, a->length, a->index);
        break;
      }
      case Op::kComputeSetTexture: {
        const TextureArg* a = arg((TextureArg*)nullptr);
        comp->setTexture(a->texture, a->index);
        break;
      }
      case Op::kComputeUseResource: {
        const ComputeUseResourceArg* a = arg((ComputeUseResourceArg*)nullptr);
        comp->useResource(a->resource, a->usage);
        break;
      }
      case Op::kComputeMemoryBarrier:
        comp->memoryBarrier(MTL::BarrierScope(arg((U32Arg*)nullptr)->value));
        break;
      case Op::kComputeWaitForFence:
        comp->waitForFence(
            static_cast<const MTL::Fence*>(arg((PtrArg*)nullptr)->object));
        break;
      case Op::kComputeUpdateFence:
        comp->updateFence(
            static_cast<const MTL::Fence*>(arg((PtrArg*)nullptr)->object));
        break;
      case Op::kComputeDispatchThreadgroups: {
        const ComputeDispatchArg* a = arg((ComputeDispatchArg*)nullptr);
        comp->dispatchThreadgroups(a->threadgroups, a->threads_per_group);
        break;
      }
      case Op::kEndCompute:
        comp->endEncoding();
        comp->release();
        real_compute_ = nullptr;
        comp = nullptr;
        break;
      case Op::kBeginBlit: {
        const BeginCmdArg* a = arg((BeginCmdArg*)nullptr);
        NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
        real_blit_ = a->cmd->blitCommandEncoder();
        if (real_blit_) {
          real_blit_->retain();
        } else {
          REXLOG_ERROR("encode thread: blitCommandEncoder failed");
        }
        blit = real_blit_;
        pool->release();
        break;
      }
      case Op::kBlitSetLabel:
        blit->setLabel(static_cast<NS::String*>(
            const_cast<void*>(arg((PtrArg*)nullptr)->object)));
        break;
      case Op::kBlitCopyBufferToBuffer: {
        const BlitCopyBufferArg* a = arg((BlitCopyBufferArg*)nullptr);
        blit->copyFromBuffer(a->src, a->src_offset, a->dst, a->dst_offset,
                             a->size);
        break;
      }
      case Op::kBlitCopyBufferToTexture: {
        const BlitCopyBufferToTextureArg* a =
            arg((BlitCopyBufferToTextureArg*)nullptr);
        blit->copyFromBuffer(a->src, a->src_offset, a->bytes_per_row,
                             a->bytes_per_image, a->size, a->dst, a->dst_slice,
                             a->dst_level, a->dst_origin);
        break;
      }
      case Op::kBlitCopyTextureToTexture: {
        const BlitCopyTextureArg* a = arg((BlitCopyTextureArg*)nullptr);
        blit->copyFromTexture(a->src, a->src_slice, a->src_level, a->src_origin,
                              a->size, a->dst, a->dst_slice, a->dst_level,
                              a->dst_origin);
        break;
      }
      case Op::kBlitCopyTextureWhole: {
        const BlitCopyTextureWholeArg* a =
            arg((BlitCopyTextureWholeArg*)nullptr);
        blit->copyFromTexture(a->src, a->dst);
        break;
      }
      case Op::kBlitWaitForFence:
        blit->waitForFence(
            static_cast<const MTL::Fence*>(arg((PtrArg*)nullptr)->object));
        break;
      case Op::kBlitUpdateFence:
        blit->updateFence(
            static_cast<const MTL::Fence*>(arg((PtrArg*)nullptr)->object));
        break;
      case Op::kEndBlit:
        blit->endEncoding();
        blit->release();
        real_blit_ = nullptr;
        blit = nullptr;
        break;
      case Op::kFinishCommandBuffer: {
        const FinishCommandBufferArg* a = arg((FinishCommandBufferArg*)nullptr);
        NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
        if (a->precommit_cmd) {
          a->precommit_cmd->addCompletedHandler(
              ^(MTL::CommandBuffer* completed_cmd) {
                completed_cmd->release();
              });
          if (a->before_commit) {
            a->before_commit();
          }
          a->precommit_cmd->commit();
        }
        if (a->completed_handlers) {
          for (auto& handler : *a->completed_handlers) {
            a->cmd->addCompletedHandler(handler);
          }
          delete a->completed_handlers;
        }
        if (a->wait_event) {
          a->cmd->encodeWait(a->wait_event, a->wait_value);
        }
        if (a->signal_event) {
          a->cmd->encodeSignalEvent(a->signal_event, a->signal_value);
        }
        if (a->before_commit) {
          a->before_commit();
        }
        // Reserve FIFO order on the shared MTLCommandQueue before notifying
        // enqueue waiters, allowing Swap/Presenter command buffers to submit
        // behind `cmd` while the kernel commit runs on this worker thread.
        a->cmd->enqueue();
        pending_enqueues_completed_.fetch_add(1, std::memory_order_seq_cst);
        if (commit_waiter_.load(std::memory_order_seq_cst)) {
          std::lock_guard<std::mutex> lock(mutex_);
          done_cv_.notify_one();
        }
        a->cmd->commit();
        a->cmd->release();
        pool->release();
        pending_commits_completed_.fetch_add(1, std::memory_order_seq_cst);
        if (commit_waiter_.load(std::memory_order_seq_cst)) {
          std::lock_guard<std::mutex> lock(mutex_);
          done_cv_.notify_one();
        }
        break;
      }
      case Op::kCommitStandalone: {
        const CommitStandaloneArg* a = arg((CommitStandaloneArg*)nullptr);
        NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
        a->cmd->addCompletedHandler(^(MTL::CommandBuffer* completed_cmd) {
          completed_cmd->release();
        });
        if (a->before_commit) {
          a->before_commit();
        }
        a->cmd->enqueue();
        pending_enqueues_completed_.fetch_add(1, std::memory_order_seq_cst);
        if (commit_waiter_.load(std::memory_order_seq_cst)) {
          std::lock_guard<std::mutex> lock(mutex_);
          done_cv_.notify_one();
        }
        a->cmd->commit();
        pool->release();
        pending_commits_completed_.fetch_add(1, std::memory_order_seq_cst);
        if (commit_waiter_.load(std::memory_order_seq_cst)) {
          std::lock_guard<std::mutex> lock(mutex_);
          done_cv_.notify_one();
        }
        break;
      }
    }
  }
}

}  // namespace rex::gpu::v10::metal
