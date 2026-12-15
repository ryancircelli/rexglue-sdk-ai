// SPDX-License-Identifier: BSD-3-Clause
// metal_frame_generator.h - 2x frame generation: the frame halfway between two colour frames, from motion the GPU
// estimates itself (the guest gives no motion vectors).
//
// Per pair (prev, curr), one command buffer:
//   1. Luma pyramid of both frames at 1/2, 1/4 and 1/8 resolution (R16Float).
//   2. Coarse-to-fine block matching, forward (prev -> curr) and backward (curr -> prev): a full +-5 search at 1/8,
//      +-2 around the median of the coarser level at 1/4, +-1 plus a sub-pixel parabola fit at 1/2 (about +-50
//      full-resolution pixels in all). Matching cost: mean absolute luma difference over a 13-tap 5x5 pattern plus a
//      small pull towards the predicted vector, so flat areas inherit the motion around them. A 3x3 median of the
//      final flows removes outliers without blurring motion edges.
//   3. Scene cut: pixels whose best backward match is still poor, or disagrees with the forward flow, are counted
//      on the GPU; past half of the frame the output is curr unchanged (no ghosting across cuts).
//   4. The midpoint (t = 0.5), by one of two backends:
//      compute  per output pixel x: prev is sampled at p with p + F(p)/2 = x and curr at q with q + B(q)/2 = x
//               (fixed-point iterations), then blended by visibility: a forward-backward mismatch at q means q was
//               hidden in prev (take curr), at p that p becomes hidden in curr (take prev). Pixels outside the frame
//               count as hidden. Any Apple GPU.
//      metalfx  MTLFXFrameInterpolator (macOS / iOS 26, supportsDevice) fed the backward flow as its motion vectors
//               (with zero motion it does not interpolate at all) and a flat depth.
//      Both then keep curr exactly on a scene cut and at static pixels (curr == prev here and in most of the 3x3
//      around it, e.g. a HUD).
//
// Not thread-safe; manual reference counting (like the presenter).
#pragma once

#import <Metal/Metal.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace rex::gpu::v10::metal {

class MetalFrameGenerator {
 public:
  enum class Backend { kCompute, kMetalFX };
  // Usage the caller's prev, curr and out textures need (either backend).
  static constexpr MTLTextureUsage kTextureUsage =
      MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;

  // MTLFXFrameInterpolator is available (OS 26) and supports this device.
  static bool MetalFXSupported(id<MTLDevice> device);

  MetalFrameGenerator(id<MTLDevice> device, Backend backend);
  ~MetalFrameGenerator();
  MetalFrameGenerator(const MetalFrameGenerator&) = delete;
  MetalFrameGenerator& operator=(const MetalFrameGenerator&) = delete;

  // Compiles the kernels (once; tens of milliseconds). False with *error on failure.
  bool Initialize(std::string* error);
  Backend backend() const { return backend_; }

  // Encodes the frame halfway between prev and curr (same size and float-readable colour format, kTextureUsage)
  // into `out` (same size and format, kTextureUsage). Scratch is allocated for the size on first use and again on a
  // resize. MetalFX keeps history: pass reset_history unless prev is the previous call's curr. delta_time: seconds
  // between prev and curr. Returns the slot to pass to SceneCut, or -1 on failure (nothing encoded). If the MetalFX
  // interpolator cannot be made, the backend falls back to compute for good.
  int Encode(id<MTLCommandBuffer> command_buffer, id<MTLTexture> prev, id<MTLTexture> curr, id<MTLTexture> out,
             bool reset_history = false, float delta_time = 1.0f / 30.0f);

  // After the command buffer of the Encode that returned `slot` completed: true if it was a scene cut (the output is
  // then curr unchanged). Valid until three more Encodes.
  bool SceneCut(int slot) const;

  // Frees every texture, buffer and the MetalFX interpolator (the compiled kernels stay). The next Encode allocates
  // again.
  void Release();
  size_t AllocatedBytes() const;

 private:
  bool EnsureScratch(uint32_t width, uint32_t height);
  bool EnsureMetalFX(MTLPixelFormat format, uint32_t width, uint32_t height);
  void Dispatch(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline, uint32_t width,
                uint32_t height);

  static constexpr int kLevels = 3;
  static constexpr int kSlots = 4;

  id<MTLDevice> device_ = nil;
  Backend backend_;
  id<MTLComputePipelineState> down_rgb_ = nil, down_r_ = nil, flow_coarse_ = nil, flow_mid_ = nil,
                              flow_fine_ = nil, median_ = nil, synth_ = nil, motion_ = nil, fixup_ = nil;
  // Index 0 = 1/2 resolution, 2 = 1/8.
  id<MTLTexture> luma_prev_[kLevels] = {}, luma_curr_[kLevels] = {};
  id<MTLTexture> flow_fwd_[kLevels] = {}, flow_bwd_[kLevels] = {};
  id<MTLTexture> final_fwd_ = nil, final_bwd_ = nil;
  id<MTLBuffer> cut_counters_ = nil;  // kSlots uints, shared storage
  uint32_t width_ = 0, height_ = 0;
  uint64_t encodes_ = 0;
  uint32_t cut_threshold_ = 0;  // of the last Encode
  size_t allocated_bytes_ = 0;
  // MetalFX backend: id<MTLFXFrameInterpolator>, its full-resolution motion (RG16Float) and flat depth (R32Float).
  id fx_ = nil;
  id<MTLTexture> fx_motion_ = nil, fx_depth_ = nil;
  MTLPixelFormat fx_format_ = MTLPixelFormatInvalid;
};

}  // namespace rex::gpu::v10::metal
