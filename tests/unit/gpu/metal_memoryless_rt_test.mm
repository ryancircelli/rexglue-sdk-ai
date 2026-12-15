// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

#include <catch2/catch_test_macros.hpp>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "rex/graphics/metal/metal_render_target_cache.h"

using rex::gpu::v10::metal::CanUseMemorylessRenderTarget;
using rex::gpu::v10::metal::IsMemorylessLoadStoreValid;

namespace {
constexpr MTL::TextureUsage kRt = MTL::TextureUsageRenderTarget;
constexpr MTL::TextureUsage kRead = MTL::TextureUsageShaderRead;
constexpr MTL::TextureUsage kWrite = MTL::TextureUsageShaderWrite;
constexpr MTL::TextureUsage kView = MTL::TextureUsagePixelFormatView;
}  // namespace

TEST_CASE("memoryless: transient render-pass-only targets qualify on Apple GPUs",
          "[gpu][metal]") {
  // Dummy colour target and fallback depth attachment.
  CHECK(CanUseMemorylessRenderTarget(true, kRt, false));
  // Same target without an Apple TBDR GPU stays in memory.
  CHECK_FALSE(CanUseMemorylessRenderTarget(false, kRt, false));
}

TEST_CASE("memoryless: EDRAM-backed, sampled or viewed targets never qualify",
          "[gpu][metal]") {
  // Real EDRAM colour target: sampled by dumps/resolves, kept across passes.
  CHECK_FALSE(CanUseMemorylessRenderTarget(true, kRt | kRead, true));
  // Real EDRAM depth target: sampled plus a stencil view.
  CHECK_FALSE(CanUseMemorylessRenderTarget(true, kRt | kRead | kView, true));
  // Any one of these alone rules memoryless out, even for a transient target.
  CHECK_FALSE(CanUseMemorylessRenderTarget(true, kRt | kRead, false));
  CHECK_FALSE(CanUseMemorylessRenderTarget(true, kRt | kWrite, false));
  CHECK_FALSE(CanUseMemorylessRenderTarget(true, kRt | kView, false));
  CHECK_FALSE(CanUseMemorylessRenderTarget(true, kRt, true));
  // Not a render target at all (transfer dummies, EDRAM buffer views).
  CHECK_FALSE(CanUseMemorylessRenderTarget(true, kRead, false));
}

TEST_CASE("memoryless: attachments never load or store", "[gpu][metal]") {
  CHECK(IsMemorylessLoadStoreValid(MTL::LoadActionDontCare, MTL::StoreActionDontCare));
  CHECK(IsMemorylessLoadStoreValid(MTL::LoadActionClear, MTL::StoreActionDontCare));
  CHECK_FALSE(IsMemorylessLoadStoreValid(MTL::LoadActionLoad, MTL::StoreActionDontCare));
  CHECK_FALSE(IsMemorylessLoadStoreValid(MTL::LoadActionDontCare, MTL::StoreActionStore));
  CHECK_FALSE(IsMemorylessLoadStoreValid(MTL::LoadActionClear, MTL::StoreActionStore));
  CHECK_FALSE(
      IsMemorylessLoadStoreValid(MTL::LoadActionDontCare, MTL::StoreActionMultisampleResolve));
}

TEST_CASE("memoryless: eligible 4x MSAA colour and depth run a pass on this GPU",
          "[gpu][metal]") {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      SKIP("no Metal device");
    }
    bool apple = [device supportsFamily:MTLGPUFamilyApple1];
    REQUIRE(CanUseMemorylessRenderTarget(apple, kRt, false) == apple);
    if (!apple) {
      SKIP("not an Apple GPU");
    }
    auto make = [&](MTLPixelFormat format) {
      MTLTextureDescriptor* d =
          [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                             width:256
                                                            height:128
                                                         mipmapped:NO];
      d.textureType = MTLTextureType2DMultisample;
      d.sampleCount = 4;
      d.usage = MTLTextureUsage(kRt);
      d.storageMode = MTLStorageModeMemoryless;
      return [device newTextureWithDescriptor:d];
    };
    id<MTLTexture> color = make(MTLPixelFormatRGBA8Unorm);
    id<MTLTexture> depth = make(MTLPixelFormatDepth32Float);
    REQUIRE(color);
    REQUIRE(depth);
    CHECK(color.allocatedSize == 0);
    CHECK(depth.allocatedSize == 0);

    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = color;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    rp.depthAttachment.texture = depth;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    REQUIRE(enc);
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
  }
}
