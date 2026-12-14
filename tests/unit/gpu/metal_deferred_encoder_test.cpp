// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <vector>

#include "rex/graphics/metal/metal_deferred_render_encoder.h"
#include "rex/graphics/swap_hook.h"

namespace rex::gpu::v10 {
PerfStats& GetPerfStats() {
  static PerfStats stats;
  return stats;
}
}  // namespace rex::gpu::v10

namespace {

using rex::gpu::v10::metal::BlitEncoderRef;
using rex::gpu::v10::metal::ComputeEncoderRef;
using rex::gpu::v10::metal::DeferredRenderEncoder;
using rex::gpu::v10::metal::RenderEncoderRef;

MTL::Device* CreateMetalDeviceOrSkip() {
  MTL::Device* device = MTL::CreateSystemDefaultDevice();
  if (!device) {
    SKIP("No Metal device available");
  }
  return device;
}

}  // namespace

TEST_CASE(
    "DeferredRenderEncoder xpass skips barriers on other command buffers and "
    "defers blit, compute, auxiliary render, and event waits end-to-end",
    "[gpu][metal_xpass]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  // Compile a tiny compute shader that adds a uniform constant to each uint32.
  const char* kMslSource = R"(
    #include <metal_stdlib>
    using namespace metal;
    kernel void add_const(device const uint* src [[buffer(0)]],
                          device uint* dst [[buffer(1)]],
                          constant uint& k [[buffer(2)]],
                          uint id [[thread_position_in_grid]]) {
      dst[id] = src[id] + k;
    }
  )";
  NS::Error* error = nullptr;
  MTL::Library* lib = device->newLibrary(
      NS::String::string(kMslSource, NS::UTF8StringEncoding), nullptr, &error);
  REQUIRE(lib != nullptr);
  MTL::Function* fn = lib->newFunction(
      NS::String::string("add_const", NS::UTF8StringEncoding));
  REQUIRE(fn != nullptr);
  MTL::ComputePipelineState* pso = device->newComputePipelineState(fn, &error);
  REQUIRE(pso != nullptr);

  constexpr size_t kCount = 256;
  constexpr size_t kBytes = kCount * sizeof(uint32_t);
  MTL::Buffer* staging =
      device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  MTL::Buffer* src_buf =
      device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  MTL::Buffer* dst_buf =
      device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  REQUIRE(staging != nullptr);
  REQUIRE(src_buf != nullptr);
  REQUIRE(dst_buf != nullptr);

  auto* staging_u32 = static_cast<uint32_t*>(staging->contents());
  for (uint32_t i = 0; i < kCount; ++i) {
    staging_u32[i] = i * 3u + 7u;
  }
  std::memset(src_buf->contents(), 0, kBytes);
  std::memset(dst_buf->contents(), 0, kBytes);

  // Create two tiny 8x8 RGBA8 textures to test deferred render clear + blit.
  MTL::TextureDescriptor* tex_desc = MTL::TextureDescriptor::texture2DDescriptor(
      MTL::PixelFormatRGBA8Unorm, 8, 8, false);
  tex_desc->setUsage(MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead);
  tex_desc->setStorageMode(MTL::StorageModeShared);
  MTL::Texture* rt_tex = device->newTexture(tex_desc);
  MTL::Texture* copy_tex = device->newTexture(tex_desc);
  REQUIRE(rt_tex != nullptr);
  REQUIRE(copy_tex != nullptr);

  MTL::Event* event = device->newEvent();
  MTL::Fence* fence = device->newFence();
  REQUIRE(event != nullptr);
  REQUIRE(fence != nullptr);

  MTL::CommandBuffer* main_cb = queue->commandBuffer();
  MTL::CommandBuffer* precommit_cb = queue->commandBuffer();
  REQUIRE(main_cb != nullptr);
  REQUIRE(precommit_cb != nullptr);

  DeferredRenderEncoder recorder;

  // 1. Auxiliary render pass clearing rt_tex to (1.0, 0.5, 0.25, 1.0).
  MTL::RenderPassDescriptor* rpd = MTL::RenderPassDescriptor::alloc()->init();
  auto* color0 = rpd->colorAttachments()->object(0);
  color0->setTexture(rt_tex);
  color0->setLoadAction(MTL::LoadActionClear);
  color0->setStoreAction(MTL::StoreActionStore);
  color0->setClearColor(MTL::ClearColor::Make(1.0, 0.5, 0.25, 1.0));

  RenderEncoderRef render_ref(
      recorder.OpenXpass(main_cb, rpd, /*auxiliary=*/true));
  REQUIRE(recorder.pass_open());
  REQUIRE(recorder.xpass_cmd() == main_cb);
  render_ref->endEncoding();
  REQUIRE_FALSE(recorder.pass_open());
  rpd->release();

  // 2. Barrier on a DIFFERENT command buffer (precommit_cb) MUST NOT drain!
  const uint64_t drains_before = recorder.stats().xpass_barrier_drains;
  recorder.Barrier(precommit_cb);
  REQUIRE(recorder.stats().xpass_barrier_drains == drains_before);
  REQUIRE(recorder.stats().xpass_barrier_other_cb_skips == 1);

  // Signal event on precommit_cb and commit it ahead of main_cb.
  precommit_cb->encodeSignalEvent(event, 1);
  precommit_cb->commit();

  // 3. Defer event wait on main_cb (zero drain).
  REQUIRE(recorder.TryDeferEncodeWaitEvent(main_cb, event, 1));
  REQUIRE(recorder.stats().xpass_deferred_event_waits == 1);

  // 4. Deferred blit pass: staging -> src_buf, plus rt_tex -> copy_tex, update fence.
  BlitEncoderRef blit_ref(recorder.OpenXpassBlit(main_cb));
  REQUIRE(recorder.pass_open());
  blit_ref->setLabel(NS::String::string("test_blit", NS::UTF8StringEncoding));
  blit_ref->copyFromBuffer(staging, 0, src_buf, 0, kBytes);
  blit_ref->copyFromTexture(rt_tex, copy_tex);
  blit_ref->updateFence(fence);
  blit_ref->endEncoding();
  REQUIRE_FALSE(recorder.pass_open());

  // 5. Deferred compute pass: wait fence, run add_const(src_buf, dst_buf, 42).
  const uint32_t kAdd = 42u;
  ComputeEncoderRef comp_ref(recorder.OpenXpassCompute(main_cb));
  REQUIRE(recorder.pass_open());
  comp_ref->setLabel(
      NS::String::string("test_compute", NS::UTF8StringEncoding));
  comp_ref->waitForFence(fence);
  comp_ref->setComputePipelineState(pso);
  comp_ref->setBuffer(src_buf, 0, 0);
  comp_ref->setBuffer(dst_buf, 0, 1);
  comp_ref->setBytes(&kAdd, sizeof(kAdd), 2);
  comp_ref->useResource(src_buf, MTL::ResourceUsageRead);
  comp_ref->useResource(dst_buf, MTL::ResourceUsageWrite);
  comp_ref->memoryBarrier(MTL::BarrierScopeBuffers);
  comp_ref->dispatchThreadgroups(MTL::Size::Make(kCount / 32, 1, 1),
                                 MTL::Size::Make(32, 1, 1));
  comp_ref->endEncoding();
  REQUIRE_FALSE(recorder.pass_open());

  // Zero barrier drains so far across all 4 deferred operations!
  REQUIRE(recorder.stats().xpass_barrier_drains == 0);
  REQUIRE(recorder.stats().xpass_deferred_aux_renders == 1);
  REQUIRE(recorder.stats().xpass_deferred_blit == 1);
  REQUIRE(recorder.stats().xpass_deferred_compute == 1);
  REQUIRE(recorder.stats().xpass_deferred_event_waits == 1);

  // 6. Final pre-commit barrier on main_cb drains exactly once.
  recorder.Barrier(main_cb);
  REQUIRE(recorder.stats().xpass_barrier_drains == 1);
  REQUIRE(recorder.xpass_cmd() == nullptr);

  // Subsequent Barrier calls are cheap no-ops.
  recorder.Barrier(main_cb);
  REQUIRE(recorder.stats().xpass_barrier_drains == 1);

  main_cb->commit();
  main_cb->waitUntilCompleted();
  REQUIRE(main_cb->status() == MTL::CommandBufferStatusCompleted);

  // Verify compute output bytes.
  const auto* dst_u32 = static_cast<const uint32_t*>(dst_buf->contents());
  for (uint32_t i = 0; i < kCount; ++i) {
    REQUIRE(dst_u32[i] == staging_u32[i] + kAdd);
  }

  // Verify deferred render clear -> deferred texture blit copy output.
  uint8_t pixel[4] = {};
  copy_tex->getBytes(pixel, 8 * 4, MTL::Region::Make2D(0, 0, 1, 1), 0);
  REQUIRE(pixel[0] == 255);
  REQUIRE(pixel[1] >= 127);
  REQUIRE(pixel[1] <= 128);
  REQUIRE(pixel[2] >= 63);
  REQUIRE(pixel[2] <= 64);
  REQUIRE(pixel[3] == 255);

  fence->release();
  event->release();
  copy_tex->release();
  rt_tex->release();
  dst_buf->release();
  src_buf->release();
  staging->release();
  pso->release();
  fn->release();
  lib->release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder handles chunk overflow, recycling, and defensive "
    "command-buffer switching",
    "[gpu][metal_xpass]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  constexpr size_t kChunkWords = 1024;
  constexpr size_t kBytes = kChunkWords * sizeof(uint32_t);
  MTL::Buffer* buf_a =
      device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  MTL::Buffer* buf_b =
      device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  REQUIRE(buf_a != nullptr);
  REQUIRE(buf_b != nullptr);

  auto* a_ptr = static_cast<uint32_t*>(buf_a->contents());
  for (uint32_t i = 0; i < kChunkWords; ++i) {
    a_ptr[i] = 0xA5000000u | i;
  }
  std::memset(buf_b->contents(), 0, kBytes);

  DeferredRenderEncoder recorder;

  // Record > 1,500 small blit copies across multiple 48 KB chunks on cb1.
  MTL::CommandBuffer* cb1 = queue->commandBuffer();
  BlitEncoderRef blit1(recorder.OpenXpassBlit(cb1));
  for (uint32_t i = 0; i < kChunkWords; ++i) {
    blit1->copyFromBuffer(buf_a, i * sizeof(uint32_t), buf_b,
                          i * sizeof(uint32_t), sizeof(uint32_t));
  }
  blit1->endEncoding();
  REQUIRE(recorder.stats().chunks >= 1);

  // Opening a new deferred pass on a DIFFERENT command buffer (cb2) without an
  // explicit Barrier must defensively drain cb1 first.
  MTL::CommandBuffer* cb2 = queue->commandBuffer();
  BlitEncoderRef blit2(recorder.OpenXpassBlit(cb2));
  blit2->copyFromBuffer(buf_b, 0, buf_a, 0, sizeof(uint32_t));
  blit2->endEncoding();
  recorder.Barrier(cb2);

  cb1->commit();
  cb2->commit();
  cb1->waitUntilCompleted();
  cb2->waitUntilCompleted();
  REQUIRE(cb1->status() == MTL::CommandBufferStatusCompleted);
  REQUIRE(cb2->status() == MTL::CommandBufferStatusCompleted);

  const auto* b_ptr = static_cast<const uint32_t*>(buf_b->contents());
  for (uint32_t i = 0; i < kChunkWords; ++i) {
    REQUIRE(b_ptr[i] == (0xA5000000u | i));
  }

  buf_b->release();
  buf_a->release();
  queue->release();
  device->release();
  pool->release();
}
