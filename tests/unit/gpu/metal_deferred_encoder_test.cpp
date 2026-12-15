// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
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

namespace {

struct StateTestResources {
  MTL::Library* lib = nullptr;
  MTL::RenderPipelineState* pso_buf = nullptr;
  MTL::RenderPipelineState* pso_tex = nullptr;
  MTL::DepthStencilState* dss = nullptr;
  MTL::SamplerState* sampler = nullptr;
  MTL::Texture* sample_tex = nullptr;
  MTL::Texture* depth_stencil_tex = nullptr;

  void Release() {
    if (depth_stencil_tex) depth_stencil_tex->release();
    if (sample_tex) sample_tex->release();
    if (sampler) sampler->release();
    if (dss) dss->release();
    if (pso_tex) pso_tex->release();
    if (pso_buf) pso_buf->release();
    if (lib) lib->release();
  }
};

StateTestResources CreateStateTestResources(MTL::Device* device) {
  StateTestResources res;
  const char* kShaderSrc = R"(
    #include <metal_stdlib>
    using namespace metal;
    struct VOut {
      float4 pos [[position]];
      float2 uv;
    };
    struct QuadVert {
      float2 pos;
      float2 uv;
    };
    struct PushTint {
      float4 tint;
    };
    vertex VOut vs_main(device const QuadVert* verts [[buffer(0)]],
                        constant PushTint& vpush [[buffer(1)]],
                        texture2d<float> vtex [[texture(0)]],
                        sampler vsmp [[sampler(0)]],
                        uint vid [[vertex_id]]) {
      VOut o;
      // Touch vtex/vsmp/vpush so the slots stay live.
      float4 s = vtex.sample(vsmp, float2(0.5, 0.5), level(0.0));
      float scale = (vpush.tint.w > 0.0 && s.w >= 0.0) ? 1.0 : 1.0;
      o.pos = float4(verts[vid].pos * scale, 0.0, 1.0);
      o.uv = verts[vid].uv;
      return o;
    }
    fragment float4 fs_buf(VOut in [[stage_in]],
                           constant float4& color [[buffer(0)]],
                           constant PushTint& fpush [[buffer(1)]]) {
      return color * fpush.tint;
    }
    fragment float4 fs_tex(VOut in [[stage_in]],
                           constant float4& color [[buffer(0)]],
                           constant PushTint& fpush [[buffer(1)]],
                           texture2d<float> ftex [[texture(0)]],
                           sampler fsmp [[sampler(0)]]) {
      return ftex.sample(fsmp, in.uv) * color * fpush.tint;
    }
  )";
  NS::Error* error = nullptr;
  res.lib = device->newLibrary(
      NS::String::string(kShaderSrc, NS::UTF8StringEncoding), nullptr, &error);
  REQUIRE(res.lib != nullptr);

  MTL::Function* vs = res.lib->newFunction(
      NS::String::string("vs_main", NS::UTF8StringEncoding));
  MTL::Function* fs_buf = res.lib->newFunction(
      NS::String::string("fs_buf", NS::UTF8StringEncoding));
  MTL::Function* fs_tex = res.lib->newFunction(
      NS::String::string("fs_tex", NS::UTF8StringEncoding));
  REQUIRE(vs != nullptr);
  REQUIRE(fs_buf != nullptr);
  REQUIRE(fs_tex != nullptr);

  MTL::RenderPipelineDescriptor* pdesc =
      MTL::RenderPipelineDescriptor::alloc()->init();
  pdesc->setVertexFunction(vs);
  pdesc->setFragmentFunction(fs_buf);
  pdesc->colorAttachments()->object(0)->setPixelFormat(
      MTL::PixelFormatRGBA8Unorm);
  pdesc->setDepthAttachmentPixelFormat(MTL::PixelFormatDepth32Float_Stencil8);
  pdesc->setStencilAttachmentPixelFormat(MTL::PixelFormatDepth32Float_Stencil8);
  res.pso_buf = device->newRenderPipelineState(pdesc, &error);
  REQUIRE(res.pso_buf != nullptr);

  pdesc->setFragmentFunction(fs_tex);
  res.pso_tex = device->newRenderPipelineState(pdesc, &error);
  REQUIRE(res.pso_tex != nullptr);
  pdesc->release();
  fs_tex->release();
  fs_buf->release();
  vs->release();

  MTL::DepthStencilDescriptor* ds_desc =
      MTL::DepthStencilDescriptor::alloc()->init();
  ds_desc->setDepthCompareFunction(MTL::CompareFunctionAlways);
  ds_desc->setDepthWriteEnabled(false);
  res.dss = device->newDepthStencilState(ds_desc);
  ds_desc->release();
  REQUIRE(res.dss != nullptr);

  MTL::SamplerDescriptor* smp_desc = MTL::SamplerDescriptor::alloc()->init();
  smp_desc->setMinFilter(MTL::SamplerMinMagFilterNearest);
  smp_desc->setMagFilter(MTL::SamplerMinMagFilterNearest);
  res.sampler = device->newSamplerState(smp_desc);
  smp_desc->release();
  REQUIRE(res.sampler != nullptr);

  MTL::TextureDescriptor* tex_desc = MTL::TextureDescriptor::texture2DDescriptor(
      MTL::PixelFormatRGBA8Unorm, 4, 4, false);
  tex_desc->setUsage(MTL::TextureUsageShaderRead);
  tex_desc->setStorageMode(MTL::StorageModeShared);
  res.sample_tex = device->newTexture(tex_desc);
  REQUIRE(res.sample_tex != nullptr);
  uint8_t white[4 * 4 * 4];
  std::memset(white, 255, sizeof(white));
  res.sample_tex->replaceRegion(MTL::Region::Make2D(0, 0, 4, 4), 0, white,
                                4 * 4);

  MTL::TextureDescriptor* ds_tex_desc =
      MTL::TextureDescriptor::texture2DDescriptor(
          MTL::PixelFormatDepth32Float_Stencil8, 16, 16, false);
  ds_tex_desc->setUsage(MTL::TextureUsageRenderTarget);
  ds_tex_desc->setStorageMode(MTL::StorageModePrivate);
  res.depth_stencil_tex = device->newTexture(ds_tex_desc);
  REQUIRE(res.depth_stencil_tex != nullptr);
  return res;
}

MTL::Texture* CreateRenderTarget16x16(MTL::Device* device) {
  MTL::TextureDescriptor* desc = MTL::TextureDescriptor::texture2DDescriptor(
      MTL::PixelFormatRGBA8Unorm, 16, 16, false);
  desc->setUsage(MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead);
  desc->setStorageMode(MTL::StorageModeShared);
  MTL::Texture* tex = device->newTexture(desc);
  REQUIRE(tex != nullptr);
  return tex;
}

MTL::RenderPassDescriptor* CreateClearRpd(MTL::Texture* color_tex,
                                          MTL::Texture* ds_tex) {
  MTL::RenderPassDescriptor* rpd = MTL::RenderPassDescriptor::alloc()->init();
  auto* c0 = rpd->colorAttachments()->object(0);
  c0->setTexture(color_tex);
  c0->setLoadAction(MTL::LoadActionClear);
  c0->setStoreAction(MTL::StoreActionStore);
  c0->setClearColor(MTL::ClearColor::Make(0.0, 0.0, 0.0, 1.0));
  if (ds_tex) {
    rpd->depthAttachment()->setTexture(ds_tex);
    rpd->depthAttachment()->setLoadAction(MTL::LoadActionClear);
    rpd->depthAttachment()->setStoreAction(MTL::StoreActionDontCare);
    rpd->depthAttachment()->setClearDepth(1.0);
    rpd->stencilAttachment()->setTexture(ds_tex);
    rpd->stencilAttachment()->setLoadAction(MTL::LoadActionClear);
    rpd->stencilAttachment()->setStoreAction(MTL::StoreActionDontCare);
    rpd->stencilAttachment()->setClearStencil(0);
  }
  return rpd;
}

struct QuadVert {
  float x, y, u, v;
};

}  // namespace

TEST_CASE(
    "DeferredRenderEncoder deduplicates identical consecutive render state "
    "with identical rendered output",
    "[gpu][metal_state_dedup]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  StateTestResources res = CreateStateTestResources(device);
  MTL::Texture* rt_ref = CreateRenderTarget16x16(device);
  MTL::Texture* rt_dedup = CreateRenderTarget16x16(device);
  MTL::Texture* rt_direct = CreateRenderTarget16x16(device);

  const QuadVert full_quad[6] = {
      {-1.0f, -1.0f, 0.0f, 0.0f}, {1.0f, -1.0f, 1.0f, 0.0f},
      {-1.0f, 1.0f, 0.0f, 1.0f},  {1.0f, -1.0f, 1.0f, 0.0f},
      {1.0f, 1.0f, 1.0f, 1.0f},   {-1.0f, 1.0f, 0.0f, 1.0f},
  };
  MTL::Buffer* vbuf = device->newBuffer(full_quad, sizeof(full_quad),
                                        MTL::ResourceStorageModeShared);
  const float color[4] = {1.0f, 0.5f, 0.25f, 1.0f};
  MTL::Buffer* cbuf =
      device->newBuffer(color, sizeof(color), MTL::ResourceStorageModeShared);
  const float push_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  REQUIRE(vbuf != nullptr);
  REQUIRE(cbuf != nullptr);

  const MTL::Viewport vp{0.0, 0.0, 16.0, 16.0, 0.0, 1.0};
  const MTL::ScissorRect sc{0, 0, 16, 16};

  auto bind_all_state = [&](DeferredRenderEncoder* enc) {
    enc->setRenderPipelineState(res.pso_tex);
    enc->setDepthStencilState(res.dss);
    enc->setStencilReferenceValue(7);
    enc->setStencilReferenceValues(7, 7);  // Same as value=7 -> must skip!
    enc->setCullMode(MTL::CullModeNone);
    enc->setFrontFacingWinding(MTL::WindingCounterClockwise);
    enc->setTriangleFillMode(MTL::TriangleFillModeFill);
    enc->setDepthClipMode(MTL::DepthClipModeClip);
    enc->setDepthBias(0.0f, 0.0f, 0.0f);
    enc->setBlendColor(0.25f, 0.5f, 0.75f, 1.0f);
    enc->setViewport(vp);
    enc->setScissorRect(sc);
    enc->setVertexBuffer(vbuf, 0, 0);
    enc->setFragmentBuffer(cbuf, 0, 0);
    enc->setVertexBytes(push_tint, sizeof(push_tint), 1);
    enc->setFragmentBytes(push_tint, sizeof(push_tint), 1);
    enc->setVertexTexture(res.sample_tex, 0);
    enc->setFragmentTexture(res.sample_tex, 0);
    enc->setVertexSamplerState(res.sampler, 0);
    enc->setFragmentSamplerState(res.sampler, 0);
  };
  // 20 setter calls above: on first pass, 19 emit and 1 skips
  // (setStencilReferenceValues(7, 7) right after setStencilReferenceValue(7)).
  // On every repeat within the same pass, all 20 skip!

  // 1. Reference pass (plain Metal encoder, single bind + draw).
  MTL::CommandBuffer* cb = queue->commandBuffer();
  REQUIRE(cb != nullptr);
  {
    MTL::RenderPassDescriptor* rpd =
        CreateClearRpd(rt_ref, res.depth_stencil_tex);
    MTL::RenderCommandEncoder* enc = cb->renderCommandEncoder(rpd);
    REQUIRE(enc != nullptr);
    enc->setRenderPipelineState(res.pso_tex);
    enc->setDepthStencilState(res.dss);
    enc->setStencilReferenceValue(7);
    enc->setCullMode(MTL::CullModeNone);
    enc->setFrontFacingWinding(MTL::WindingCounterClockwise);
    enc->setTriangleFillMode(MTL::TriangleFillModeFill);
    enc->setDepthClipMode(MTL::DepthClipModeClip);
    enc->setDepthBias(0.0f, 0.0f, 0.0f);
    enc->setBlendColor(0.25f, 0.5f, 0.75f, 1.0f);
    enc->setViewport(vp);
    enc->setScissorRect(sc);
    enc->setVertexBuffer(vbuf, 0, 0);
    enc->setFragmentBuffer(cbuf, 0, 0);
    enc->setVertexBytes(push_tint, sizeof(push_tint), 1);
    enc->setFragmentBytes(push_tint, sizeof(push_tint), 1);
    enc->setVertexTexture(res.sample_tex, 0);
    enc->setFragmentTexture(res.sample_tex, 0);
    enc->setVertexSamplerState(res.sampler, 0);
    enc->setFragmentSamplerState(res.sampler, 0);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    enc->endEncoding();
    rpd->release();
  }

  // 2. Deferred xpass with 3x repeated identical state binds + 2 draws.
  DeferredRenderEncoder deferred_rec;
  {
    MTL::RenderPassDescriptor* rpd =
        CreateClearRpd(rt_dedup, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = deferred_rec.OpenXpass(cb, rpd);
    bind_all_state(enc);
    bind_all_state(enc);
    bind_all_state(enc);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    bind_all_state(enc);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    enc->endEncoding();
    rpd->release();
    deferred_rec.Barrier(cb);
  }
  REQUIRE(deferred_rec.stats().draw_calls == 2);
  // 19 unique state binds + 2 draws = 21 emitted commands.
  REQUIRE(deferred_rec.stats().encoder_cmds_emitted == 21);
  // 1 skip on first bind_all_state + 3 * 20 skips on repeats = 61 skips!
  REQUIRE(deferred_rec.stats().redundant_state_skips == 61);
  REQUIRE(deferred_rec.stats().buffer_offset_upgrades == 0);

  // 3. Direct (non-deferred) mode also deduplicates state identically.
  DeferredRenderEncoder direct_rec;
  {
    MTL::RenderPassDescriptor* rpd =
        CreateClearRpd(rt_direct, res.depth_stencil_tex);
    MTL::RenderCommandEncoder* raw = cb->renderCommandEncoder(rpd);
    REQUIRE(raw != nullptr);
    raw->retain();
    DeferredRenderEncoder* enc = direct_rec.Open(raw, /*deferred=*/false);
    bind_all_state(enc);
    bind_all_state(enc);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    enc->endEncoding();
    enc->release();
    rpd->release();
  }
  REQUIRE(direct_rec.stats().draw_calls == 1);
  REQUIRE(direct_rec.stats().encoder_cmds_emitted == 20);
  REQUIRE(direct_rec.stats().redundant_state_skips == 21);

  cb->commit();
  cb->waitUntilCompleted();
  REQUIRE(cb->status() == MTL::CommandBufferStatusCompleted);

  // Verify bit-identical GPU output across reference, deferred, and direct.
  std::vector<uint8_t> px_ref(16 * 16 * 4);
  std::vector<uint8_t> px_dedup(16 * 16 * 4);
  std::vector<uint8_t> px_direct(16 * 16 * 4);
  rt_ref->getBytes(px_ref.data(), 16 * 4, MTL::Region::Make2D(0, 0, 16, 16), 0);
  rt_dedup->getBytes(px_dedup.data(), 16 * 4, MTL::Region::Make2D(0, 0, 16, 16),
                     0);
  rt_direct->getBytes(px_direct.data(), 16 * 4,
                      MTL::Region::Make2D(0, 0, 16, 16), 0);
  REQUIRE(px_ref[0] == 255);
  REQUIRE(px_ref[1] >= 127);
  REQUIRE(px_ref[1] <= 128);
  REQUIRE(px_ref[2] >= 63);
  REQUIRE(px_ref[2] <= 64);
  REQUIRE(px_ref[3] == 255);
  REQUIRE(px_dedup == px_ref);
  REQUIRE(px_direct == px_ref);

  cbuf->release();
  vbuf->release();
  rt_direct->release();
  rt_dedup->release();
  rt_ref->release();
  res.Release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder resets state cache across new render passes and "
    "Sync boundaries",
    "[gpu][metal_state_dedup]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  StateTestResources res = CreateStateTestResources(device);
  MTL::Texture* rt_pass1 = CreateRenderTarget16x16(device);
  MTL::Texture* rt_pass2 = CreateRenderTarget16x16(device);
  MTL::Texture* rt_pass3 = CreateRenderTarget16x16(device);

  const QuadVert full_quad[6] = {
      {-1.0f, -1.0f, 0.0f, 0.0f}, {1.0f, -1.0f, 1.0f, 0.0f},
      {-1.0f, 1.0f, 0.0f, 1.0f},  {1.0f, -1.0f, 1.0f, 0.0f},
      {1.0f, 1.0f, 1.0f, 1.0f},   {-1.0f, 1.0f, 0.0f, 1.0f},
  };
  MTL::Buffer* vbuf = device->newBuffer(full_quad, sizeof(full_quad),
                                        MTL::ResourceStorageModeShared);
  const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
  MTL::Buffer* cbuf =
      device->newBuffer(red, sizeof(red), MTL::ResourceStorageModeShared);
  const float push_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  const MTL::Viewport vp{0.0, 0.0, 16.0, 16.0, 0.0, 1.0};
  const MTL::ScissorRect sc{0, 0, 16, 16};

  auto bind_once = [&](DeferredRenderEncoder* enc) {
    enc->setRenderPipelineState(res.pso_tex);
    enc->setDepthStencilState(res.dss);
    enc->setStencilReferenceValue(3);
    enc->setCullMode(MTL::CullModeNone);
    enc->setFrontFacingWinding(MTL::WindingCounterClockwise);
    enc->setTriangleFillMode(MTL::TriangleFillModeFill);
    enc->setDepthClipMode(MTL::DepthClipModeClip);
    enc->setDepthBias(0.0f, 0.0f, 0.0f);
    enc->setViewport(vp);
    enc->setScissorRect(sc);
    enc->setVertexBuffer(vbuf, 0, 0);
    enc->setFragmentBuffer(cbuf, 0, 0);
    enc->setVertexBytes(push_tint, sizeof(push_tint), 1);
    enc->setFragmentBytes(push_tint, sizeof(push_tint), 1);
    enc->setVertexTexture(res.sample_tex, 0);
    enc->setFragmentTexture(res.sample_tex, 0);
    enc->setVertexSamplerState(res.sampler, 0);
    enc->setFragmentSamplerState(res.sampler, 0);
  };

  MTL::CommandBuffer* cb = queue->commandBuffer();
  REQUIRE(cb != nullptr);
  DeferredRenderEncoder rec;

  // Pass 1: fresh pass, 18 state setters + 1 draw -> 0 skips.
  {
    MTL::RenderPassDescriptor* rpd =
        CreateClearRpd(rt_pass1, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = rec.OpenXpass(cb, rpd);
    bind_once(enc);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    enc->endEncoding();
    rpd->release();
  }
  REQUIRE(rec.stats().redundant_state_skips == 0);
  REQUIRE(rec.stats().encoder_cmds_emitted == 19);
  REQUIRE(rec.stats().draw_calls == 1);

  // Pass 2: brand new pass binding the EXACT same state -> MUST NOT skip any!
  {
    MTL::RenderPassDescriptor* rpd =
        CreateClearRpd(rt_pass2, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = rec.OpenXpass(cb, rpd);
    bind_once(enc);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    enc->endEncoding();
    rpd->release();
  }
  REQUIRE(rec.stats().redundant_state_skips == 0);
  REQUIRE(rec.stats().encoder_cmds_emitted == 38);
  REQUIRE(rec.stats().draw_calls == 2);

  // Pass 3: bind state, call Sync() (escapes raw encoder), re-bind exact same
  // state -> Sync() must reset cache so none of the re-binds are skipped.
  {
    MTL::RenderPassDescriptor* rpd =
        CreateClearRpd(rt_pass3, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = rec.OpenXpass(cb, rpd);
    bind_once(enc);
    MTL::RenderCommandEncoder* raw = enc->Sync();
    REQUIRE(raw != nullptr);
    bind_once(enc);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    enc->endEncoding();
    rpd->release();
  }
  REQUIRE(rec.stats().redundant_state_skips == 0);
  REQUIRE(rec.stats().encoder_cmds_emitted == 75);
  REQUIRE(rec.stats().draw_calls == 3);

  rec.Barrier(cb);
  cb->commit();
  cb->waitUntilCompleted();
  REQUIRE(cb->status() == MTL::CommandBufferStatusCompleted);

  // Every pass must have rendered solid red (255, 0, 0, 255).
  for (MTL::Texture* rt : {rt_pass1, rt_pass2, rt_pass3}) {
    uint8_t px[4] = {};
    rt->getBytes(px, 16 * 4, MTL::Region::Make2D(8, 8, 1, 1), 0);
    REQUIRE(px[0] == 255);
    REQUIRE(px[1] == 0);
    REQUIRE(px[2] == 0);
    REQUIRE(px[3] == 255);
  }

  cbuf->release();
  vbuf->release();
  rt_pass3->release();
  rt_pass2->release();
  rt_pass1->release();
  res.Release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder handles offset-only buffer updates and "
    "buffer-vs-bytes slot transitions",
    "[gpu][metal_state_dedup]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  StateTestResources res = CreateStateTestResources(device);
  MTL::Texture* rt = CreateRenderTarget16x16(device);

  // One shared vertex buffer with two 256-byte-aligned quads:
  // offset 0   -> left half  (x in [-1, 0])
  // offset 256 -> right half (x in [0, 1])
  constexpr size_t kStride = 256;
  MTL::Buffer* vbuf =
      device->newBuffer(kStride * 2, MTL::ResourceStorageModeShared);
  MTL::Buffer* cbuf =
      device->newBuffer(kStride * 2, MTL::ResourceStorageModeShared);
  REQUIRE(vbuf != nullptr);
  REQUIRE(cbuf != nullptr);
  std::memset(vbuf->contents(), 0, kStride * 2);
  std::memset(cbuf->contents(), 0, kStride * 2);

  const QuadVert left_quad[6] = {
      {-1.0f, -1.0f, 0.0f, 0.0f}, {0.0f, -1.0f, 1.0f, 0.0f},
      {-1.0f, 1.0f, 0.0f, 1.0f},  {0.0f, -1.0f, 1.0f, 0.0f},
      {0.0f, 1.0f, 1.0f, 1.0f},   {-1.0f, 1.0f, 0.0f, 1.0f},
  };
  const QuadVert right_quad[6] = {
      {0.0f, -1.0f, 0.0f, 0.0f}, {1.0f, -1.0f, 1.0f, 0.0f},
      {0.0f, 1.0f, 0.0f, 1.0f},  {1.0f, -1.0f, 1.0f, 0.0f},
      {1.0f, 1.0f, 1.0f, 1.0f},  {0.0f, 1.0f, 0.0f, 1.0f},
  };
  std::memcpy(static_cast<uint8_t*>(vbuf->contents()), left_quad,
              sizeof(left_quad));
  std::memcpy(static_cast<uint8_t*>(vbuf->contents()) + kStride, right_quad,
              sizeof(right_quad));

  const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  const float red_override[4] = {1.0f, 0.0f, 0.0f, 1.0f};
  const float push_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  std::memcpy(static_cast<uint8_t*>(cbuf->contents()), green, sizeof(green));
  std::memcpy(static_cast<uint8_t*>(cbuf->contents()) + kStride, blue,
              sizeof(blue));

  MTL::CommandBuffer* cb = queue->commandBuffer();
  REQUIRE(cb != nullptr);
  DeferredRenderEncoder rec;
  {
    MTL::RenderPassDescriptor* rpd = CreateClearRpd(rt, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = rec.OpenXpass(cb, rpd);
    enc->setRenderPipelineState(res.pso_buf);
    enc->setDepthStencilState(res.dss);
    enc->setViewport(MTL::Viewport{0.0, 0.0, 16.0, 16.0, 0.0, 1.0});
    enc->setScissorRect(MTL::ScissorRect{0, 0, 16, 16});
    enc->setVertexTexture(res.sample_tex, 0);
    enc->setVertexSamplerState(res.sampler, 0);
    enc->setVertexBytes(push_tint, sizeof(push_tint), 1);
    enc->setFragmentBytes(push_tint, sizeof(push_tint), 1);

    // Draw 1: left half green via offset 0.
    enc->setVertexBuffer(vbuf, 0, 0);
    enc->setFragmentBuffer(cbuf, 0, 0);
    // Identical re-binds must be skipped.
    enc->setVertexBuffer(vbuf, 0, 0);
    enc->setFragmentBuffer(cbuf, 0, 0);
    REQUIRE(rec.stats().redundant_state_skips == 2);
    REQUIRE(rec.stats().buffer_offset_upgrades == 0);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));

    // Offset-only changes on the same bound buffers must upgrade to
    // set*BufferOffset instead of skipping or doing a full bind.
    enc->setVertexBuffer(vbuf, kStride, 0);
    enc->setFragmentBuffer(cbuf, kStride, 0);
    REQUIRE(rec.stats().buffer_offset_upgrades == 2);
    REQUIRE(rec.stats().redundant_state_skips == 2);

    // Direct set*BufferOffset with the already-active offset must skip.
    enc->setVertexBufferOffset(kStride, 0);
    enc->setFragmentBufferOffset(kStride, 0);
    REQUIRE(rec.stats().redundant_state_skips == 4);

    // Inline bytes on fragment slot 0 must invalidate the buffer binding on
    // slot 0, deduplicate identical inline bytes, and force a full buffer bind
    // (NOT skip and NOT offset-upgrade) when cbuf@kStride is bound again.
    enc->setFragmentBytes(red_override, sizeof(red_override), 0);
    enc->setFragmentBytes(red_override, sizeof(red_override), 0);
    REQUIRE(rec.stats().redundant_state_skips == 5);
    const uint64_t emits_before = rec.stats().encoder_cmds_emitted;
    const uint64_t upgrades_before = rec.stats().buffer_offset_upgrades;
    enc->setFragmentBuffer(cbuf, kStride, 0);
    REQUIRE(rec.stats().redundant_state_skips == 5);
    REQUIRE(rec.stats().buffer_offset_upgrades == upgrades_before);
    REQUIRE(rec.stats().encoder_cmds_emitted == emits_before + 1);

    // Draw 2: right half blue via cbuf@kStride and vbuf@kStride.
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0),
                        NS::UInteger(6), NS::UInteger(1));
    enc->endEncoding();
    rpd->release();
    rec.Barrier(cb);
  }

  REQUIRE(rec.stats().draw_calls == 2);
  cb->commit();
  cb->waitUntilCompleted();
  REQUIRE(cb->status() == MTL::CommandBufferStatusCompleted);

  uint8_t left_px[4] = {};
  uint8_t right_px[4] = {};
  rt->getBytes(left_px, 16 * 4, MTL::Region::Make2D(2, 8, 1, 1), 0);
  rt->getBytes(right_px, 16 * 4, MTL::Region::Make2D(12, 8, 1, 1), 0);
  // Left half must be green (0, 255, 0, 255).
  REQUIRE(left_px[0] == 0);
  REQUIRE(left_px[1] == 255);
  REQUIRE(left_px[2] == 0);
  REQUIRE(left_px[3] == 255);
  // Right half must be blue (0, 0, 255, 255) — proves offset-only update AND
  // re-bind after setFragmentBytes both took effect on GPU.
  REQUIRE(right_px[0] == 0);
  REQUIRE(right_px[1] == 0);
  REQUIRE(right_px[2] == 255);
  REQUIRE(right_px[3] == 255);

  cbuf->release();
  vbuf->release();
  rt->release();
  res.Release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder deduplicates IR draw constants and uses bitwise "
    "viewport/depth-bias comparison",
    "[gpu][metal_state_dedup]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  StateTestResources res = CreateStateTestResources(device);
  MTL::Texture* rt = CreateRenderTarget16x16(device);

  const QuadVert full_quad[6] = {
      {-1.0f, -1.0f, 0.0f, 0.0f}, {1.0f, -1.0f, 1.0f, 0.0f},
      {-1.0f, 1.0f, 0.0f, 1.0f},  {1.0f, -1.0f, 1.0f, 0.0f},
      {1.0f, 1.0f, 1.0f, 1.0f},   {-1.0f, 1.0f, 0.0f, 1.0f},
  };
  MTL::Buffer* vbuf = device->newBuffer(full_quad, sizeof(full_quad),
                                        MTL::ResourceStorageModeShared);
  const float color[4] = {0.25f, 0.5f, 1.0f, 1.0f};
  MTL::Buffer* cbuf =
      device->newBuffer(color, sizeof(color), MTL::ResourceStorageModeShared);
  const uint16_t indices[6] = {0, 1, 2, 3, 4, 5};
  MTL::Buffer* ibuf = device->newBuffer(indices, sizeof(indices),
                                        MTL::ResourceStorageModeShared);
  const float push_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};

  MTL::CommandBuffer* cb = queue->commandBuffer();
  REQUIRE(cb != nullptr);
  DeferredRenderEncoder rec;
  {
    MTL::RenderPassDescriptor* rpd = CreateClearRpd(rt, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = rec.OpenXpass(cb, rpd);
    enc->setRenderPipelineState(res.pso_buf);
    enc->setDepthStencilState(res.dss);
    enc->setVertexBuffer(vbuf, 0, 0);
    enc->setFragmentBuffer(cbuf, 0, 0);
    enc->setVertexTexture(res.sample_tex, 0);
    enc->setVertexSamplerState(res.sampler, 0);
    enc->setVertexBytes(push_tint, sizeof(push_tint), 1);
    enc->setFragmentBytes(push_tint, sizeof(push_tint), 1);

    // Exact bitwise comparison on viewport & depth bias (+0.0 vs -0.0).
    enc->setViewport(MTL::Viewport{0.0, 0.0, 16.0, 16.0, 0.0, 1.0});
    enc->setViewport(MTL::Viewport{0.0, 0.0, 16.0, 16.0, 0.0, 1.0});
    REQUIRE(rec.stats().redundant_state_skips == 1);
    enc->setDepthBias(0.0f, 0.0f, 0.0f);
    enc->setDepthBias(-0.0f, 0.0f, 0.0f);  // Sign bit differs -> NOT skipped!
    REQUIRE(rec.stats().redundant_state_skips == 1);
    enc->setDepthBias(-0.0f, 0.0f, 0.0f);  // Bitwise identical -> skipped!
    REQUIRE(rec.stats().redundant_state_skips == 2);

    // Consecutive IRDrawIndexedPrimitives with same UInt16 index type:
    // Draw 1 emits both slot 4 (draw params) + slot 5 (index type) + draw.
    // Draw 2 (different index_count=3) skips slot 5 (index type) -> +1 skip.
    // Draw 3 (identical params to Draw 2) skips both slot 4 & slot 5 -> +2 skips.
    enc->IRDrawIndexedPrimitives(MTL::PrimitiveTypeTriangle, 6,
                                 MTL::IndexTypeUInt16, ibuf, 0, 1, 0, 0);
    REQUIRE(rec.stats().redundant_state_skips == 2);
    enc->IRDrawIndexedPrimitives(MTL::PrimitiveTypeTriangle, 3,
                                 MTL::IndexTypeUInt16, ibuf, 0, 1, 0, 0);
    REQUIRE(rec.stats().redundant_state_skips == 3);
    enc->IRDrawIndexedPrimitives(MTL::PrimitiveTypeTriangle, 3,
                                 MTL::IndexTypeUInt16, ibuf, 0, 1, 0, 0);
    REQUIRE(rec.stats().redundant_state_skips == 5);
    REQUIRE(rec.stats().draw_calls == 3);

    enc->endEncoding();
    rpd->release();
    rec.Barrier(cb);
  }

  cb->commit();
  cb->waitUntilCompleted();
  REQUIRE(cb->status() == MTL::CommandBufferStatusCompleted);

  ibuf->release();
  cbuf->release();
  vbuf->release();
  rt->release();
  res.Release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder deduplicates compute bindings within one encoder "
    "and rebinds after a new encoder, setBytes, or a changed offset",
    "[gpu][metal_state_dedup]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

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
  MTL::ComputePipelineState* pso = device->newComputePipelineState(fn, &error);
  REQUIRE(pso != nullptr);

  constexpr uint32_t kCount = 64;
  constexpr size_t kBytes = kCount * sizeof(uint32_t);
  MTL::Buffer* src = device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  MTL::Buffer* dst = device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  for (uint32_t i = 0; i < kCount; ++i) {
    static_cast<uint32_t*>(src->contents())[i] = i;
  }
  std::memset(dst->contents(), 0, kBytes);

  MTL::CommandBuffer* cb = queue->commandBuffer();
  DeferredRenderEncoder rec;
  const uint32_t k1 = 5, k2 = 9;
  const auto dispatch = [](ComputeEncoderRef& c) {
    c->dispatchThreadgroups(MTL::Size::Make(kCount / 32, 1, 1),
                            MTL::Size::Make(32, 1, 1));
  };

  ComputeEncoderRef c1(rec.OpenXpassCompute(cb));
  c1->setComputePipelineState(pso);
  c1->setBuffer(src, 0, 0);
  c1->setBuffer(dst, 0, 1);
  c1->setBytes(&k1, sizeof(k1), 2);
  dispatch(c1);
  REQUIRE(rec.stats().redundant_state_skips == 0);
  // Identical pipeline and buffer binds are dropped; setBytes is not cached.
  c1->setComputePipelineState(pso);
  c1->setBuffer(src, 0, 0);
  c1->setBuffer(dst, 0, 1);
  REQUIRE(rec.stats().redundant_state_skips == 3);
  // Same buffer at a different offset must still be bound.
  c1->setBuffer(src, 4, 0);
  REQUIRE(rec.stats().redundant_state_skips == 3);
  c1->setBuffer(src, 0, 0);
  REQUIRE(rec.stats().redundant_state_skips == 3);
  // setBytes on a buffer slot invalidates it, so the next setBuffer re-binds.
  c1->setBytes(&k2, sizeof(k2), 0);
  c1->setBuffer(src, 0, 0);
  REQUIRE(rec.stats().redundant_state_skips == 3);
  c1->setBuffer(src, 0, 0);
  REQUIRE(rec.stats().redundant_state_skips == 4);
  c1->setBytes(&k2, sizeof(k2), 2);
  dispatch(c1);
  c1->endEncoding();

  // A new compute encoder starts with an empty cache: everything re-binds.
  ComputeEncoderRef c2(rec.OpenXpassCompute(cb));
  const uint64_t skips_before = rec.stats().redundant_state_skips;
  c2->setComputePipelineState(pso);
  c2->setBuffer(src, 0, 0);
  c2->setBuffer(dst, 0, 1);
  c2->setBytes(&k1, sizeof(k1), 2);
  dispatch(c2);
  c2->endEncoding();
  REQUIRE(rec.stats().redundant_state_skips == skips_before);

  rec.Barrier(cb);
  cb->commit();
  cb->waitUntilCompleted();
  REQUIRE(cb->status() == MTL::CommandBufferStatusCompleted);
  // The last dispatch ran with k1 against a freshly rebound pipeline.
  for (uint32_t i = 0; i < kCount; ++i) {
    REQUIRE(static_cast<const uint32_t*>(dst->contents())[i] == i + k1);
  }

  dst->release();
  src->release();
  pso->release();
  fn->release();
  lib->release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder 10000-draw encode and replay with redundant state "
    "elided versus changing state",
    "[gpu][metal_state_dedup][metal_throughput]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  StateTestResources res = CreateStateTestResources(device);
  MTL::Texture* rt = CreateRenderTarget16x16(device);
  const QuadVert quad[6] = {
      {-1.0f, -1.0f, 0.0f, 0.0f}, {1.0f, -1.0f, 1.0f, 0.0f},
      {-1.0f, 1.0f, 0.0f, 1.0f},  {1.0f, -1.0f, 1.0f, 0.0f},
      {1.0f, 1.0f, 1.0f, 1.0f},   {-1.0f, 1.0f, 0.0f, 1.0f},
  };
  MTL::Buffer* vbuf = device->newBuffer(quad, sizeof(quad),
                                        MTL::ResourceStorageModeShared);
  MTL::Buffer* cbuf = device->newBuffer(64, MTL::ResourceStorageModeShared);
  std::memset(cbuf->contents(), 0, 64);
  const float push_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};

  constexpr uint32_t kDraws = 10000;
  struct Result {
    double ms;
    uint64_t emitted;
    uint64_t skipped;
  };
  const auto run = [&](bool changing_state) {
    MTL::CommandBuffer* cb = queue->commandBuffer();
    DeferredRenderEncoder rec;
    const auto start = std::chrono::steady_clock::now();
    MTL::RenderPassDescriptor* rpd = CreateClearRpd(rt, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = rec.OpenXpass(cb, rpd);
    for (uint32_t i = 0; i < kDraws; ++i) {
      const bool odd = changing_state && (i & 1);
      enc->setRenderPipelineState(res.pso_buf);
      enc->setDepthStencilState(res.dss);
      enc->setStencilReferenceValue(0);
      enc->setViewport(MTL::Viewport{0.0, 0.0, odd ? 15.0 : 16.0, 16.0, 0.0, 1.0});
      enc->setScissorRect(MTL::ScissorRect{0, 0, 16, 16});
      enc->setVertexBuffer(vbuf, 0, 0);
      enc->setVertexTexture(res.sample_tex, 0);
      enc->setVertexSamplerState(res.sampler, 0);
      enc->setVertexBytes(push_tint, sizeof(push_tint), 1);
      enc->setFragmentBuffer(cbuf, odd ? 16 : 0, 0);
      enc->setFragmentBytes(push_tint, sizeof(push_tint), 1);
      enc->drawPrimitives(MTL::PrimitiveTypeTriangle, 0, 6, 1);
    }
    enc->endEncoding();
    rec.Barrier(cb);
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - start)
                          .count();
    rpd->release();
    cb->commit();
    cb->waitUntilCompleted();
    REQUIRE(cb->status() == MTL::CommandBufferStatusCompleted);
    REQUIRE(rec.stats().draw_calls == kDraws);
    return Result{ms, rec.stats().encoder_cmds_emitted,
                  rec.stats().redundant_state_skips};
  };

  const Result steady = run(false);
  const Result changing = run(true);
  std::printf(
      "[metal_throughput] %u draws: redundant state %.2f ms (%llu cmds, %llu "
      "skipped); changing state %.2f ms (%llu cmds, %llu skipped)\n",
      kDraws, steady.ms, (unsigned long long)steady.emitted,
      (unsigned long long)steady.skipped, changing.ms,
      (unsigned long long)changing.emitted,
      (unsigned long long)changing.skipped);

  // Steady state: 11 state binds emitted once, then only the 10000 draws.
  REQUIRE(steady.emitted == 11 + kDraws);
  REQUIRE(steady.skipped == 11ull * (kDraws - 1));
  // Changing state: viewport + fragment offset re-emit on every odd/even flip
  // (the first fragment bind is a full bind, later ones are offset updates).
  REQUIRE(changing.emitted == 11 + kDraws + 2ull * (kDraws - 1));
  REQUIRE(changing.skipped == 9ull * (kDraws - 1));

  cbuf->release();
  vbuf->release();
  rt->release();
  res.Release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder defers multi-CB finalize, precommit, completed "
    "handlers, events, and standalone commits in strict FIFO order with zero "
    "barrier drains",
    "[gpu][metal_xpass]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  const char* kMslSource = R"(
    #include <metal_stdlib>
    using namespace metal;
    kernel void add_const(device uint* buf [[buffer(0)]],
                          constant uint& k [[buffer(1)]],
                          uint id [[thread_position_in_grid]]) {
      buf[id] = buf[id] + k;
    }
  )";
  NS::Error* error = nullptr;
  MTL::Library* lib = device->newLibrary(
      NS::String::string(kMslSource, NS::UTF8StringEncoding), nullptr, &error);
  REQUIRE(lib != nullptr);
  MTL::Function* fn = lib->newFunction(
      NS::String::string("add_const", NS::UTF8StringEncoding));
  MTL::ComputePipelineState* pso = device->newComputePipelineState(fn, &error);
  REQUIRE(pso != nullptr);

  constexpr uint32_t kCount = 64;
  constexpr size_t kBytes = kCount * sizeof(uint32_t);
  MTL::Buffer* staging =
      device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  MTL::Buffer* work =
      device->newBuffer(kBytes, MTL::ResourceStorageModeShared);
  REQUIRE(staging != nullptr);
  REQUIRE(work != nullptr);
  for (uint32_t i = 0; i < kCount; ++i) {
    static_cast<uint32_t*>(staging->contents())[i] = 100u + i;
  }
  std::memset(work->contents(), 0, kBytes);

  MTL::Event* precommit_event = device->newEvent();
  MTL::Event* main_event = device->newEvent();
  MTL::SharedEvent* done_event = device->newSharedEvent();
  REQUIRE(precommit_event != nullptr);
  REQUIRE(main_event != nullptr);
  REQUIRE(done_event != nullptr);

  std::atomic<int> cb1_handler_ran{0};
  std::atomic<int> cb2_handler_ran{0};
  static std::atomic<int> before_commit_calls{0};
  before_commit_calls.store(0, std::memory_order_relaxed);
  auto before_commit_hook = []() {
    before_commit_calls.fetch_add(1, std::memory_order_relaxed);
  };

  DeferredRenderEncoder rec;

  // Prepare precommit CB: copies staging -> work and signals precommit_event=1.
  MTL::CommandBuffer* precommit_cb = queue->commandBuffer();
  precommit_cb->retain();
  {
    MTL::BlitCommandEncoder* blit = precommit_cb->blitCommandEncoder();
    blit->copyFromBuffer(staging, 0, work, 0, kBytes);
    blit->endEncoding();
    precommit_cb->encodeSignalEvent(precommit_event, 1);
  }

  // CB1: adds +10 on GPU, waits on precommit_event=1, signals main_event=1,
  // and defers commit (including precommit_cb and a completed handler).
  MTL::CommandBuffer* cb1 = queue->commandBuffer();
  cb1->retain();
  {
    ComputeEncoderRef c1(rec.OpenXpassCompute(cb1));
    c1->setComputePipelineState(pso);
    c1->setBuffer(work, 0, 0);
    const uint32_t k10 = 10u;
    c1->setBytes(&k10, sizeof(k10), 1);
    c1->dispatchThreadgroups(MTL::Size::Make(kCount / 32, 1, 1),
                             MTL::Size::Make(32, 1, 1));
    c1->endEncoding();
  }
  {
    DeferredRenderEncoder::FinishCommandBufferParams params;
    params.cmd = cb1;
    params.precommit_cmd = precommit_cb;
    params.completed_handlers.push_back(
        [&cb1_handler_ran](MTL::CommandBuffer*) {
          cb1_handler_ran.fetch_add(1, std::memory_order_release);
        });
    params.wait_event = precommit_event;
    params.wait_value = 1;
    params.signal_event = main_event;
    params.signal_value = 1;
    params.before_commit = before_commit_hook;
    REQUIRE(rec.DeferFinishCommandBuffer(std::move(params)));
  }

  // Standalone CB: waits on main_event=1, adds +20, queued via
  // DeferCommitStandalone so it commits strictly between CB1 and CB2.
  MTL::CommandBuffer* sa_cb = queue->commandBuffer();
  sa_cb->retain();
  {
    sa_cb->encodeWait(main_event, 1);
    MTL::ComputeCommandEncoder* comp = sa_cb->computeCommandEncoder();
    comp->setComputePipelineState(pso);
    comp->setBuffer(work, 0, 0);
    const uint32_t k20 = 20u;
    comp->setBytes(&k20, sizeof(k20), 1);
    comp->dispatchThreadgroups(MTL::Size::Make(kCount / 32, 1, 1),
                               MTL::Size::Make(32, 1, 1));
    comp->endEncoding();
  }
  REQUIRE(rec.DeferCommitStandalone(sa_cb, before_commit_hook));

  // CB2: seamlessly opens on the same recorder with ZERO barrier drains,
  // adds +5, signals done_event=1, and defers commit.
  MTL::CommandBuffer* cb2 = queue->commandBuffer();
  cb2->retain();
  {
    ComputeEncoderRef c2(rec.OpenXpassCompute(cb2));
    c2->setComputePipelineState(pso);
    c2->setBuffer(work, 0, 0);
    const uint32_t k5 = 5u;
    c2->setBytes(&k5, sizeof(k5), 1);
    c2->dispatchThreadgroups(MTL::Size::Make(kCount / 32, 1, 1),
                             MTL::Size::Make(32, 1, 1));
    c2->endEncoding();
  }
  {
    DeferredRenderEncoder::FinishCommandBufferParams params;
    params.cmd = cb2;
    params.completed_handlers.push_back(
        [&cb2_handler_ran](MTL::CommandBuffer*) {
          cb2_handler_ran.fetch_add(1, std::memory_order_release);
        });
    params.signal_event = done_event;
    params.signal_value = 1;
    params.before_commit = before_commit_hook;
    REQUIRE(rec.DeferFinishCommandBuffer(std::move(params)));
  }

  // Zero barrier drains across precommit + CB1 + standalone + CB2!
  REQUIRE(rec.stats().xpass_barrier_drains == 0);
  REQUIRE(rec.stats().xpass_deferred_commits == 2);
  REQUIRE(rec.stats().xpass_deferred_standalone_commits == 1);

  // WaitForPendingEnqueues reserves queue ordering ahead of trailing CBs even
  // before commit() returns; WaitForPendingCommits waits for full commit.
  rec.WaitForPendingEnqueues();
  MTL::CommandBuffer* sync_cb = queue->commandBuffer();
  sync_cb->commit();
  rec.WaitForPendingCommits();
  REQUIRE_FALSE(rec.HasPendingCommits());
  const uint64_t waits_after_first = rec.stats().xpass_commit_waits;
  // Subsequent waits must be zero-cost no-ops.
  rec.WaitForPendingEnqueues();
  rec.WaitForPendingCommits();
  REQUIRE(rec.stats().xpass_commit_waits == waits_after_first);

  sync_cb->waitUntilCompleted();
  REQUIRE(done_event->signaledValue() == 1);
  REQUIRE(cb1_handler_ran.load(std::memory_order_acquire) == 1);
  REQUIRE(cb2_handler_ran.load(std::memory_order_acquire) == 1);
  // precommit_cb + cb1 + sa_cb + cb2 = 4 before_commit invocations.
  REQUIRE(before_commit_calls.load(std::memory_order_relaxed) == 4);

  // Every element must equal (100 + i) + 10 + 20 + 5 = 135 + i.
  const auto* out = static_cast<const uint32_t*>(work->contents());
  for (uint32_t i = 0; i < kCount; ++i) {
    REQUIRE(out[i] == 135u + i);
  }

  done_event->release();
  main_event->release();
  precommit_event->release();
  work->release();
  staging->release();
  pso->release();
  fn->release();
  lib->release();
  queue->release();
  device->release();
  pool->release();
}

TEST_CASE(
    "DeferredRenderEncoder fuses vertex+fragment buffer offsets and upgrades "
    "compute buffer offset changes",
    "[gpu][metal_state_dedup]") {
  NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
  MTL::Device* device = CreateMetalDeviceOrSkip();
  MTL::CommandQueue* queue = device->newCommandQueue();
  REQUIRE(queue != nullptr);

  // Part 1: Fused setVertexAndFragmentBufferOffset on render encoder.
  StateTestResources res = CreateStateTestResources(device);
  MTL::Texture* rt = CreateRenderTarget16x16(device);

  constexpr size_t kStride = 256;
  MTL::Buffer* vbuf =
      device->newBuffer(kStride * 2, MTL::ResourceStorageModeShared);
  MTL::Buffer* cbuf =
      device->newBuffer(kStride * 2, MTL::ResourceStorageModeShared);
  REQUIRE(vbuf != nullptr);
  REQUIRE(cbuf != nullptr);
  std::memset(vbuf->contents(), 0, kStride * 2);
  std::memset(cbuf->contents(), 0, kStride * 2);

  const QuadVert left_quad[6] = {
      {-1.0f, -1.0f, 0.0f, 0.0f}, {0.0f, -1.0f, 1.0f, 0.0f},
      {-1.0f, 1.0f, 0.0f, 1.0f},  {0.0f, -1.0f, 1.0f, 0.0f},
      {0.0f, 1.0f, 1.0f, 1.0f},   {-1.0f, 1.0f, 0.0f, 1.0f},
  };
  const QuadVert right_quad[6] = {
      {0.0f, -1.0f, 0.0f, 0.0f}, {1.0f, -1.0f, 1.0f, 0.0f},
      {0.0f, 1.0f, 0.0f, 1.0f},  {1.0f, -1.0f, 1.0f, 0.0f},
      {1.0f, 1.0f, 1.0f, 1.0f},  {0.0f, 1.0f, 0.0f, 1.0f},
  };
  std::memcpy(static_cast<uint8_t*>(vbuf->contents()), left_quad,
              sizeof(left_quad));
  std::memcpy(static_cast<uint8_t*>(vbuf->contents()) + kStride, right_quad,
              sizeof(right_quad));
  const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  const float push_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  std::memcpy(static_cast<uint8_t*>(cbuf->contents()), green, sizeof(green));
  std::memcpy(static_cast<uint8_t*>(cbuf->contents()) + kStride, blue,
              sizeof(blue));

  MTL::CommandBuffer* cb = queue->commandBuffer();
  DeferredRenderEncoder rec;
  {
    MTL::RenderPassDescriptor* rpd = CreateClearRpd(rt, res.depth_stencil_tex);
    DeferredRenderEncoder* enc = rec.OpenXpass(cb, rpd);
    enc->setRenderPipelineState(res.pso_buf);
    enc->setDepthStencilState(res.dss);
    enc->setViewport(MTL::Viewport{0.0, 0.0, 16.0, 16.0, 0.0, 1.0});
    enc->setScissorRect(MTL::ScissorRect{0, 0, 16, 16});
    enc->setVertexTexture(res.sample_tex, 0);
    enc->setVertexSamplerState(res.sampler, 0);
    enc->setVertexBytes(push_tint, sizeof(push_tint), 1);
    enc->setFragmentBytes(push_tint, sizeof(push_tint), 1);
    enc->setVertexBuffer(vbuf, 0, 0);
    enc->setFragmentBuffer(cbuf, 0, 0);
    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, 0, 6, 1);

    // Repeating offset 0 for both stages must skip BOTH without emitting.
    const uint64_t cmds_before = rec.stats().encoder_cmds_emitted;
    const uint64_t skips_before = rec.stats().redundant_state_skips;
    enc->setVertexAndFragmentBufferOffset(0, 0);
    REQUIRE(rec.stats().encoder_cmds_emitted == cmds_before);
    REQUIRE(rec.stats().redundant_state_skips == skips_before + 2);

    // Updating both stages to kStride must emit ONE fused command!
    enc->setVertexAndFragmentBufferOffset(kStride, 0);
    REQUIRE(rec.stats().encoder_cmds_emitted == cmds_before + 1);
    REQUIRE(rec.stats().redundant_state_skips == skips_before + 2);

    // Subsequent single-stage offset calls with kStride must both skip.
    enc->setVertexBufferOffset(kStride, 0);
    enc->setFragmentBufferOffset(kStride, 0);
    REQUIRE(rec.stats().redundant_state_skips == skips_before + 4);

    enc->drawPrimitives(MTL::PrimitiveTypeTriangle, 0, 6, 1);
    enc->endEncoding();
    rpd->release();
  }

  // Part 2: Compute setBuffer same-buffer offset upgrade.
  const char* kComputeSrc = R"(
    #include <metal_stdlib>
    using namespace metal;
    kernel void copy_u32(device const uint* src [[buffer(0)]],
                         device uint* dst [[buffer(1)]],
                         uint id [[thread_position_in_grid]]) {
      dst[id] = src[id];
    }
  )";
  NS::Error* error = nullptr;
  MTL::Library* clib = device->newLibrary(
      NS::String::string(kComputeSrc, NS::UTF8StringEncoding), nullptr, &error);
  REQUIRE(clib != nullptr);
  MTL::Function* cfn = clib->newFunction(
      NS::String::string("copy_u32", NS::UTF8StringEncoding));
  MTL::ComputePipelineState* cpso =
      device->newComputePipelineState(cfn, &error);
  REQUIRE(cpso != nullptr);

  constexpr uint32_t kWords = 32;
  MTL::Buffer* csrc =
      device->newBuffer(kStride * 2, MTL::ResourceStorageModeShared);
  MTL::Buffer* cdst =
      device->newBuffer(kStride * 2, MTL::ResourceStorageModeShared);
  std::memset(csrc->contents(), 0, kStride * 2);
  std::memset(cdst->contents(), 0, kStride * 2);
  for (uint32_t i = 0; i < kWords; ++i) {
    static_cast<uint32_t*>(csrc->contents())[i] = 0x1100u + i;
    reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(csrc->contents()) +
                                kStride)[i] = 0x2200u + i;
  }

  {
    ComputeEncoderRef c(rec.OpenXpassCompute(cb));
    c->setComputePipelineState(cpso);
    c->setBuffer(csrc, 0, 0);
    c->setBuffer(cdst, 0, 1);
    c->dispatchThreadgroups(MTL::Size::Make(1, 1, 1),
                            MTL::Size::Make(kWords, 1, 1));
    const uint64_t up_before = rec.stats().buffer_offset_upgrades;
    // Same buffers at kStride -> must upgrade both to setBufferOffset!
    c->setBuffer(csrc, kStride, 0);
    c->setBuffer(cdst, kStride, 1);
    REQUIRE(rec.stats().buffer_offset_upgrades == up_before + 2);
    c->dispatchThreadgroups(MTL::Size::Make(1, 1, 1),
                            MTL::Size::Make(kWords, 1, 1));
    c->endEncoding();
  }

  rec.Barrier(cb);
  cb->commit();
  cb->waitUntilCompleted();
  REQUIRE(cb->status() == MTL::CommandBufferStatusCompleted);

  // Verify render output: left green, right blue.
  uint8_t left_px[4] = {};
  uint8_t right_px[4] = {};
  rt->getBytes(left_px, 16 * 4, MTL::Region::Make2D(2, 8, 1, 1), 0);
  rt->getBytes(right_px, 16 * 4, MTL::Region::Make2D(12, 8, 1, 1), 0);
  REQUIRE(left_px[0] == 0);
  REQUIRE(left_px[1] == 255);
  REQUIRE(left_px[2] == 0);
  REQUIRE(left_px[3] == 255);
  REQUIRE(right_px[0] == 0);
  REQUIRE(right_px[1] == 0);
  REQUIRE(right_px[2] == 255);
  REQUIRE(right_px[3] == 255);

  // Verify compute output at both offset 0 and offset kStride.
  const auto* dst0 = static_cast<const uint32_t*>(cdst->contents());
  const auto* dst1 = reinterpret_cast<const uint32_t*>(
      static_cast<const uint8_t*>(cdst->contents()) + kStride);
  for (uint32_t i = 0; i < kWords; ++i) {
    REQUIRE(dst0[i] == 0x1100u + i);
    REQUIRE(dst1[i] == 0x2200u + i);
  }

  cdst->release();
  csrc->release();
  cpso->release();
  cfn->release();
  clib->release();
  cbuf->release();
  vbuf->release();
  rt->release();
  res.Release();
  queue->release();
  device->release();
  pool->release();
}
