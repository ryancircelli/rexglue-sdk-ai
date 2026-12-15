// SPDX-License-Identifier: BSD-3-Clause
// MetalSpatialScaler on the real GPU: a synthetic 1280x720 hard-edged pattern upscaled to 2560x1440.

#include "rex/ui/metal/metal_frame_generator.h"
#include "rex/ui/metal/metal_spatial_scaler.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using rex::gpu::v10::metal::MetalFrameGenerator;
using rex::gpu::v10::metal::MetalSpatialScaler;

namespace {

struct Image {
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> bytes;
  const uint8_t* at(uint32_t x, uint32_t y) const { return &bytes[(size_t(y) * w + x) * 4]; }
};

// Hard edges at every scale: 24 px checker over a gradient, 1 px lines, a disc. `shift` pans it right.
Image Pattern(uint32_t w, uint32_t h, uint32_t shift = 0) {
  Image img{w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const uint32_t sx = x + 4096 - shift;
      const float dx = float(sx % 512) - 256.0f, dy = float(y % 512) - 256.0f;
      uint8_t v = uint8_t(40 + (x * 60) / w);
      if (((sx / 24) + (y / 24)) & 1) v = 200;
      if (sx % 37 == 0 || y % 41 == 0) v = 0;
      if (dx * dx + dy * dy < 90.0f * 90.0f) v = 255 - v;
      uint8_t* p = &img.bytes[(size_t(y) * w + x) * 4];
      p[0] = v;
      p[1] = uint8_t(255 - v);
      p[2] = uint8_t(v / 2 + 64);
      p[3] = 255;
    }
  }
  return img;
}

float Luma(const uint8_t* p) { return 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2]; }

// Mean |dx| + |dy| of luma: higher means crisper edges.
double Sharpness(const Image& img) {
  double sum = 0.0;
  for (uint32_t y = 0; y + 1 < img.h; ++y) {
    for (uint32_t x = 0; x + 1 < img.w; ++x) {
      const float l = Luma(img.at(x, y));
      sum += std::fabs(Luma(img.at(x + 1, y)) - l) + std::fabs(Luma(img.at(x, y + 1)) - l);
    }
  }
  return sum / (double(img.w - 1) * double(img.h - 1));
}

// Pixel-centre bilinear resample (what the present pass does without MetalFX).
Image Bilinear(const Image& src, uint32_t w, uint32_t h) {
  Image img{w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
  for (uint32_t y = 0; y < h; ++y) {
    const float fy = std::clamp((float(y) + 0.5f) * src.h / h - 0.5f, 0.0f, float(src.h - 1));
    const uint32_t y0 = uint32_t(fy), y1 = std::min(y0 + 1, src.h - 1);
    for (uint32_t x = 0; x < w; ++x) {
      const float fx = std::clamp((float(x) + 0.5f) * src.w / w - 0.5f, 0.0f, float(src.w - 1));
      const uint32_t x0 = uint32_t(fx), x1 = std::min(x0 + 1, src.w - 1);
      const float tx = fx - float(x0), ty = fy - float(y0);
      for (int c = 0; c < 4; ++c) {
        const float top = src.at(x0, y0)[c] + (src.at(x1, y0)[c] - src.at(x0, y0)[c]) * tx;
        const float bottom = src.at(x0, y1)[c] + (src.at(x1, y1)[c] - src.at(x0, y1)[c]) * tx;
        img.bytes[(size_t(y) * w + x) * 4 + c] = uint8_t(std::lround(top + (bottom - top) * ty));
      }
    }
  }
  return img;
}

// Mean absolute difference per channel after box-filtering `big` down to `small`'s size: low frequencies agree.
double DownsampledDiff(const Image& big, const Image& small) {
  const uint32_t fx = big.w / small.w, fy = big.h / small.h;
  double sum = 0.0;
  for (uint32_t y = 0; y < small.h; ++y) {
    for (uint32_t x = 0; x < small.w; ++x) {
      for (int c = 0; c < 3; ++c) {
        float box = 0.0f;
        for (uint32_t j = 0; j < fy; ++j)
          for (uint32_t i = 0; i < fx; ++i) box += big.at(x * fx + i, y * fy + j)[c];
        sum += std::fabs(box / float(fx * fy) - small.at(x, y)[c]);
      }
    }
  }
  return sum / (double(small.w) * small.h * 3);
}

struct Gpu {
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> queue = [device newCommandQueue];
  ~Gpu() {
    [queue release];
    [device release];
  }

  id<MTLTexture> Upload(const Image& img, MTLTextureUsage usage = MTLTextureUsageShaderRead) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:img.w
                                                                                height:img.h
                                                                             mipmapped:NO];
    d.usage = usage;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    [t replaceRegion:MTLRegionMake2D(0, 0, img.w, img.h)
         mipmapLevel:0
           withBytes:img.bytes.data()
         bytesPerRow:img.w * 4];
    return t;
  }

  // Copies a (private) texture back through a shared buffer.
  Image Download(id<MTLTexture> t) {
    Image img{uint32_t(t.width), uint32_t(t.height), std::vector<uint8_t>(t.width * t.height * 4)};
    id<MTLBuffer> buffer = [device newBufferWithLength:img.bytes.size() options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:t
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(t.width, t.height, 1)
                        toBuffer:buffer
               destinationOffset:0
          destinationBytesPerRow:t.width * 4
        destinationBytesPerImage:img.bytes.size()];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    std::memcpy(img.bytes.data(), buffer.contents, img.bytes.size());
    [buffer release];
    return img;
  }

  // Upscales in its own command buffer; returns the GPU time in ms, or -1 when nothing was encoded.
  double Run(MetalSpatialScaler& scaler, id<MTLTexture> in, uint32_t ow, uint32_t oh, id<MTLTexture>* out) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    *out = scaler.Encode(cb, in, uint32_t(in.width), uint32_t(in.height), ow, oh);
    [cb commit];
    [cb waitUntilCompleted];
    REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    return *out ? (cb.GPUEndTime - cb.GPUStartTime) * 1000.0 : -1.0;
  }
};

std::vector<std::string> g_log;
void TestLog(bool warn, const char* message) {
  std::printf("%s%s\n", warn ? "WARN " : "", message);
  g_log.push_back(message);
}

bool NonBlank(const Image& img) {
  return std::any_of(img.bytes.begin(), img.bytes.end(), [](uint8_t v) { return v != 0 && v != 255; });
}

}  // namespace

TEST_CASE("MetalFX spatial scaler upscales 1280x720 to 2560x1440", "[gpu][metalfx]") {
  Gpu gpu;
  if (!gpu.device || !MetalSpatialScaler::Supported(gpu.device)) SKIP("no MetalFX spatial scaler on this device");
  std::printf("device: %s, Metal API validation: %s\n", gpu.device.name.UTF8String,
              std::getenv("MTL_DEBUG_LAYER") ? "on" : "off");

  const Image src = Pattern(1280, 720);
  id<MTLTexture> in = gpu.Upload(src);
  MetalSpatialScaler scaler(gpu.device, TestLog);

  g_log.clear();
  id<MTLTexture> out = nil;
  gpu.Run(scaler, in, 2560, 1440, &out);  // first run creates the scaler and its pipelines
  REQUIRE(g_log.size() == 1);
  CHECK(g_log[0] == "[upscale] MetalFX spatial upscaling enabled (1280x720 -> 2560x1440, perceptual)");
  REQUIRE(out);
  REQUIRE(out.width == 2560);
  REQUIRE(out.height == 1440);

  std::vector<double> gpu_ms;
  for (int frame = 0; frame < 120; ++frame) {
    id<MTLTexture> again = nil;
    gpu_ms.push_back(gpu.Run(scaler, in, 2560, 1440, &again));
    REQUIRE(again == out);  // same size and format: no recreation
  }
  std::sort(gpu_ms.begin(), gpu_ms.end());
  double mean = 0.0;
  for (double v : gpu_ms) mean += v;
  mean /= double(gpu_ms.size());
  std::printf("1280x720 -> 2560x1440 RGBA8: GPU mean %.3f ms, median %.3f ms, p95 %.3f ms over %zu frames\n", mean,
              gpu_ms[gpu_ms.size() / 2], gpu_ms[gpu_ms.size() * 95 / 100], gpu_ms.size());
  CHECK(mean < 4.0);

  const Image up = gpu.Download(out);
  CHECK(NonBlank(up));
  const double fx_sharp = Sharpness(up), bilinear_sharp = Sharpness(Bilinear(src, 2560, 1440));
  const double diff = DownsampledDiff(up, src);
  std::printf("edge sharpness (mean |grad| luma): MetalFX %.3f vs bilinear %.3f (x%.3f); 2x2 box vs input: %.2f/255\n",
              fx_sharp, bilinear_sharp, fx_sharp / bilinear_sharp, diff);
  CHECK(fx_sharp > bilinear_sharp * 1.05);
  CHECK(diff < 12.0);  // the same picture, not noise

  CHECK(scaler.frames() == 121);
  CHECK(scaler.MeanGpuMs() > 0.0);
  CHECK(g_log.size() == 1);  // no recreation in 120 frames
  scaler.LogTotals();
  CHECK(g_log.back().rfind("[upscale] totals: 121 frames upscaled, last 1280x720 -> 2560x1440", 0) == 0);
  [in release];
}

TEST_CASE("MetalFX spatial scaler: resize, format change, no downscale, release", "[gpu][metalfx]") {
  Gpu gpu;
  if (!gpu.device || !MetalSpatialScaler::Supported(gpu.device)) SKIP("no MetalFX spatial scaler on this device");
  MetalSpatialScaler scaler(gpu.device);
  id<MTLTexture> in720 = gpu.Upload(Pattern(1280, 720));
  id<MTLTexture> in540 = gpu.Upload(Pattern(960, 540));
  id<MTLTexture> out = nil;

  // Not an upscale (or input crop larger than texture): nothing encoded, the caller draws bilinear.
  CHECK(gpu.Run(scaler, in720, 1280, 720, &out) < 0.0);
  CHECK(gpu.Run(scaler, in720, 1920, 600, &out) < 0.0);
  {
    id<MTLCommandBuffer> bad_cb = [gpu.queue commandBuffer];
    CHECK(scaler.Encode(bad_cb, in540, 1280, 720, 2560, 1440) == nil);
    [bad_cb commit];
    [bad_cb waitUntilCompleted];
  }
  CHECK(scaler.frames() == 0);

  struct Step {
    id<MTLTexture> in;
    uint32_t ow, oh;
  } steps[] = {{in720, 2560, 1440}, {in540, 1920, 1080}, {in720, 1920, 1080}, {in720, 2560, 1440}};
  for (const Step& s : steps) {
    REQUIRE(gpu.Run(scaler, s.in, s.ow, s.oh, &out) >= 0.0);
    REQUIRE(out.width == s.ow);
    REQUIRE(out.height == s.oh);
    CHECK(NonBlank(gpu.Download(out)));
  }

  // RGB10A2, the presenter's default guest output format.
  MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm
                                                                               width:1280
                                                                              height:720
                                                                           mipmapped:NO];
  d.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> in10 = [gpu.device newTextureWithDescriptor:d];
  std::vector<uint32_t> px(1280 * 720);
  for (size_t i = 0; i < px.size(); ++i) px[i] = (3u << 30) | uint32_t((i * 7) % 1024) << 10 | uint32_t(i % 1024);
  [in10 replaceRegion:MTLRegionMake2D(0, 0, 1280, 720) mipmapLevel:0 withBytes:px.data() bytesPerRow:1280 * 4];
  REQUIRE(gpu.Run(scaler, in10, 2560, 1440, &out) >= 0.0);
  CHECK(out.pixelFormat == MTLPixelFormatRGB10A2Unorm);

  // Release (surface disconnect) mid-flight, then reuse; then destroy with a command buffer still in flight.
  id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
  REQUIRE(scaler.Encode(cb, in720, 1280, 720, 2560, 1440));
  [cb commit];
  scaler.Release();
  [cb waitUntilCompleted];
  CHECK(cb.status == MTLCommandBufferStatusCompleted);
  REQUIRE(gpu.Run(scaler, in720, 2560, 1440, &out) >= 0.0);
  {
    MetalSpatialScaler doomed(gpu.device);
    cb = [gpu.queue commandBuffer];
    REQUIRE(doomed.Encode(cb, in720, 1280, 720, 2560, 1440));
    [cb commit];
  }
  [cb waitUntilCompleted];
  CHECK(cb.status == MTLCommandBufferStatusCompleted);
  [in720 release];
  [in540 release];
  [in10 release];
}

TEST_CASE("Frame generation then MetalFX upscale in one command buffer", "[gpu][metalfx]") {
  Gpu gpu;
  if (!gpu.device || !MetalSpatialScaler::Supported(gpu.device)) SKIP("no MetalFX spatial scaler on this device");
  MetalFrameGenerator gen(gpu.device, MetalFrameGenerator::Backend::kCompute);
  std::string error;
  REQUIRE(gen.Initialize(&error));
  MetalSpatialScaler scaler(gpu.device);
  const MTLTextureUsage usage = MetalFrameGenerator::kTextureUsage;
  id<MTLTexture> prev = gpu.Upload(Pattern(1280, 720, 0), usage);
  id<MTLTexture> curr = gpu.Upload(Pattern(1280, 720, 32), usage);
  id<MTLTexture> mid = gpu.Upload(Pattern(1280, 720), usage);

  std::vector<double> gpu_ms;
  id<MTLTexture> out = nil;
  for (int i = 0; i < 31; ++i) {
    id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
    REQUIRE(gen.Encode(cb, prev, curr, mid, true) >= 0);
    out = scaler.Encode(cb, mid, 1280, 720, 2560, 1440);  // reads the generated frame directly
    REQUIRE(out);
    [cb commit];
    [cb waitUntilCompleted];
    REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    if (i) gpu_ms.push_back((cb.GPUEndTime - cb.GPUStartTime) * 1000.0);
  }
  std::sort(gpu_ms.begin(), gpu_ms.end());
  std::printf("frame gen (compute, 720p) + upscale to 1440p: GPU median %.3f ms per generated frame\n",
              gpu_ms[gpu_ms.size() / 2]);
  // The upscale is of the generated frame (its quality is the frame generator test's job), not of prev or curr.
  const Image up = gpu.Download(out), generated = gpu.Download(mid);
  const double diff = DownsampledDiff(up, generated);
  std::printf("upscaled generated frame vs generated frame (2x2 box): %.2f/255\n", diff);
  CHECK(diff < 4.0);
  CHECK(DownsampledDiff(up, generated) < DownsampledDiff(up, Pattern(1280, 720, 32)));
  [prev release];
  [curr release];
  [mid release];
}
