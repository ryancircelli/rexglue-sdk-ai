// SPDX-License-Identifier: BSD-3-Clause
// metal_spatial_scaler.mm - see metal_spatial_scaler.h. Manual reference counting.

#include "rex/ui/metal/metal_spatial_scaler.h"

#include <cstdarg>
#include <cstdio>

#if __has_include(<MetalFX/MetalFX.h>)
#import <MetalFX/MetalFX.h>
#define SS_METALFX 1
#else
#define SS_METALFX 0
#endif

namespace rex::gpu::v10::metal {

bool MetalSpatialScaler::Supported(id<MTLDevice> device) {
#if SS_METALFX
  if (@available(macOS 13.0, iOS 16.0, *)) {
    return device && [MTLFXSpatialScalerDescriptor supportsDevice:device];
  }
#endif
  return false;
}

MetalSpatialScaler::MetalSpatialScaler(id<MTLDevice> device, LogFn log)
    : device_([device retain]), log_(log), supported_(Supported(device)) {}

void MetalSpatialScaler::Log(bool warn, const char* format, ...) const {
  if (!log_) return;
  char message[256];
  va_list args;
  va_start(args, format);
  std::vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  log_(warn, message);
}

MetalSpatialScaler::~MetalSpatialScaler() {
  Release();
  [device_ release];
}

void MetalSpatialScaler::Release() {
  [scaler_ release];
  scaler_ = nil;
  [output_ release];
  output_ = nil;
  failed_ = false;  // the sizes stay for LogTotals; a nil scaler_ makes the next Encode recreate it
}

id<MTLTexture> MetalSpatialScaler::Encode(id<MTLCommandBuffer> command_buffer, id<MTLTexture> input,
                                          uint32_t in_width, uint32_t in_height, uint32_t out_width,
                                          uint32_t out_height, bool linear) {
#if SS_METALFX
  if (!supported_ || !command_buffer || !input || !in_width || !in_height) return nil;
  if (in_width > input.width || in_height > input.height) return nil;
  // MetalFX spatial only upscales.
  if (out_width < in_width || out_height < in_height || (out_width == in_width && out_height == in_height)) {
    return nil;
  }
  if (@available(macOS 13.0, iOS 16.0, *)) {
    const MTLPixelFormat format = input.pixelFormat;
    const bool same = in_width == in_width_ && in_height == in_height_ && out_width == out_width_ &&
                      out_height == out_height_ && format == format_ && linear == linear_;
    if (!same || (!scaler_ && !failed_)) {
      Release();
      in_width_ = in_width;
      in_height_ = in_height;
      out_width_ = out_width;
      out_height_ = out_height;
      format_ = format;
      linear_ = linear;
      MTLFXSpatialScalerDescriptor* desc = [[MTLFXSpatialScalerDescriptor alloc] init];
      desc.inputWidth = in_width;
      desc.inputHeight = in_height;
      desc.outputWidth = out_width;
      desc.outputHeight = out_height;
      desc.colorTextureFormat = format;
      desc.outputTextureFormat = format;
      desc.colorProcessingMode =
          linear ? MTLFXSpatialScalerColorProcessingModeLinear : MTLFXSpatialScalerColorProcessingModePerceptual;
      scaler_ = [desc newSpatialScalerWithDevice:device_];
      [desc release];
      if (scaler_) {
        id<MTLFXSpatialScaler> spatial_scaler = (id<MTLFXSpatialScaler>)scaler_;
        MTLTextureDescriptor* out_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                            width:out_width
                                                                                           height:out_height
                                                                                        mipmapped:NO];
        // Honor the minimal usage MetalFX asks for (plus ShaderRead for the presenter pass) so Apple
        // GPUs can retain lossless framebuffer compression when ShaderWrite is not required.
        out_desc.usage = spatial_scaler.outputTextureUsage | MTLTextureUsageShaderRead;
        out_desc.storageMode = MTLStorageModePrivate;
        output_ = [device_ newTextureWithDescriptor:out_desc];
        if (!output_) {
          [scaler_ release];
          scaler_ = nil;
        }
      }
      failed_ = !scaler_ || !output_;
      if (failed_) {
        Log(true, "[upscale] MetalFX spatial scaler %ux%u -> %ux%u could not be created; bilinear", in_width,
            in_height, out_width, out_height);
      } else {
        Log(false, "[upscale] MetalFX spatial upscaling enabled (%ux%u -> %ux%u, %s)", in_width, in_height,
            out_width, out_height, linear ? "linear" : "perceptual");
      }
    }
    if (failed_) return nil;
    id<MTLFXSpatialScaler> scaler = (id<MTLFXSpatialScaler>)scaler_;
    scaler.colorTexture = input;
    scaler.outputTexture = output_;
    scaler.inputContentWidth = in_width;
    scaler.inputContentHeight = in_height;
    [scaler encodeToCommandBuffer:command_buffer];
    stats_->frames.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<Stats> stats = stats_;
    [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
      const double start = done.GPUStartTime, end = done.GPUEndTime;
      if (start > 0 && end >= start) {
        stats->gpu_ns.fetch_add(uint64_t((end - start) * 1e9), std::memory_order_relaxed);
        stats->gpu_samples.fetch_add(1, std::memory_order_relaxed);
      }
    }];
    return output_;
  }
#endif
  return nil;
}

double MetalSpatialScaler::MeanGpuMs() const {
  const uint64_t gpu_samples = stats_->gpu_samples.load(std::memory_order_relaxed);
  const uint64_t gpu_ns = stats_->gpu_ns.load(std::memory_order_relaxed);
  return gpu_samples ? double(gpu_ns) / 1e6 / double(gpu_samples) : 0.0;
}

void MetalSpatialScaler::LogTotals() const {
  if (!frames()) return;
  Log(false,
      "[upscale] totals: %llu frames upscaled, last %ux%u -> %ux%u, mean GPU %.3f ms per command buffer carrying "
      "the upscale (in the presenter: upscale + output pass)",
      (unsigned long long)frames(), in_width_, in_height_, out_width_, out_height_, MeanGpuMs());
}

}  // namespace rex::gpu::v10::metal
