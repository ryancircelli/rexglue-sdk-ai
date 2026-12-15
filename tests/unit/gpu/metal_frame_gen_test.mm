// SPDX-License-Identifier: BSD-3-Clause
// MetalFrameGenerator on the real GPU: synthetic frame pairs with a known midpoint.

#include "rex/ui/metal/metal_frame_generator.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using rex::gpu::v10::metal::MetalFrameGenerator;

namespace {

struct Image {
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> rgba;  // 4 bytes per pixel
  uint8_t* at(uint32_t x, uint32_t y) { return &rgba[(size_t(y) * w + x) * 4]; }
  const uint8_t* at(uint32_t x, uint32_t y) const { return &rgba[(size_t(y) * w + x) * 4]; }
};

uint32_t Hash(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}

// Smooth multi-octave value noise, different per channel and seed: textured, no repeats.
Image Pattern(uint32_t w, uint32_t h, uint32_t seed) {
  Image img{w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
  const int cells[] = {64, 32, 16, 8, 4};
  const float weights[] = {0.35f, 0.25f, 0.18f, 0.13f, 0.09f};
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      for (int c = 0; c < 3; ++c) {
        float v = 0.0f;
        for (int o = 0; o < 5; ++o) {
          const float fx = float(x) / float(cells[o]), fy = float(y) / float(cells[o]);
          const uint32_t ix = uint32_t(fx), iy = uint32_t(fy);
          float tx = fx - float(ix), ty = fy - float(iy);
          tx = tx * tx * (3.0f - 2.0f * tx);
          ty = ty * ty * (3.0f - 2.0f * ty);
          auto r = [&](uint32_t gx, uint32_t gy) {
            return float(Hash(gx * 73856093U ^ gy * 19349663U ^ (seed * 8 + uint32_t(c * 5 + o)) * 83492791U) &
                         0xffff) /
                   65535.0f;
          };
          const float top = r(ix, iy) + (r(ix + 1, iy) - r(ix, iy)) * tx;
          const float bottom = r(ix, iy + 1) + (r(ix + 1, iy + 1) - r(ix, iy + 1)) * tx;
          v += weights[o] * (top + (bottom - top) * ty);
        }
        img.at(x, y)[c] = uint8_t(std::clamp(v * 255.0f, 0.0f, 255.0f));
      }
      img.at(x, y)[3] = 255;
    }
  }
  return img;
}

Image Crop(const Image& src, uint32_t ox, uint32_t oy, uint32_t w, uint32_t h) {
  Image img{w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
  for (uint32_t y = 0; y < h; ++y) std::copy_n(src.at(ox, oy + y), size_t(w) * 4, img.at(0, y));
  return img;
}

struct Region {
  uint32_t x0, y0, x1, y1;
  bool Contains(uint32_t x, uint32_t y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

// Mean absolute RGB difference (0..255); `inside` / `outside` restrict it to or outside a region.
double Mae(const Image& a, const Image& b, const Region* inside = nullptr, const Region* outside = nullptr) {
  double sum = 0.0;
  size_t n = 0;
  for (uint32_t y = 0; y < a.h; ++y) {
    for (uint32_t x = 0; x < a.w; ++x) {
      if ((inside && !inside->Contains(x, y)) || (outside && outside->Contains(x, y))) continue;
      for (int c = 0; c < 3; ++c) sum += std::abs(int(a.at(x, y)[c]) - int(b.at(x, y)[c]));
      n += 3;
    }
  }
  return n ? sum / double(n) : 0.0;
}

double Psnr(double mse) { return mse > 0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0; }

double Mse(const Image& a, const Image& b) {
  double sum = 0.0;
  for (size_t i = 0; i < a.rgba.size(); ++i) {
    if (i % 4 == 3) continue;
    const double d = double(a.rgba[i]) - double(b.rgba[i]);
    sum += d * d;
  }
  return sum / double(a.rgba.size() / 4 * 3);
}

Image Blend(const Image& a, const Image& b) {
  Image img = a;
  for (size_t i = 0; i < a.rgba.size(); ++i) img.rgba[i] = uint8_t((int(a.rgba[i]) + int(b.rgba[i]) + 1) / 2);
  return img;
}

struct Gpu {
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> queue = [device newCommandQueue];
  ~Gpu() {
    [queue release];
    [device release];
  }

  id<MTLTexture> Texture(uint32_t w, uint32_t h, MTLPixelFormat format = MTLPixelFormatRGBA8Unorm,
                         MTLTextureUsage usage = 0) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:w
                                                                                height:h
                                                                             mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | usage;
    d.storageMode = MTLStorageModeShared;
    return [device newTextureWithDescriptor:d];
  }
  id<MTLTexture> Upload(const Image& img, MTLTextureUsage usage = 0) {
    id<MTLTexture> t = Texture(img.w, img.h, MTLPixelFormatRGBA8Unorm, usage);
    [t replaceRegion:MTLRegionMake2D(0, 0, img.w, img.h) mipmapLevel:0 withBytes:img.rgba.data() bytesPerRow:img.w * 4];
    return t;
  }
  static Image Download(id<MTLTexture> t) {
    Image img{uint32_t(t.width), uint32_t(t.height), std::vector<uint8_t>(t.width * t.height * 4)};
    [t getBytes:img.rgba.data() bytesPerRow:img.w * 4 fromRegion:MTLRegionMake2D(0, 0, img.w, img.h) mipmapLevel:0];
    return img;
  }
};

// Runs the generator once; *gpu_ms = the command buffer's GPU time. Fails the test on any Metal error.
struct RunResult {
  Image out;
  bool scene_cut = false;
  double gpu_ms = 0.0;
};

// Streams `frames` through the generator as the presenter does (a history reset on the first pair, then each pair's
// prev is the previous pair's curr) and returns the result for the last pair. The MetalFX backend outputs curr for
// the first pair after a reset, so tests stream a few frames before the pair they measure. Fails on any Metal error.
RunResult Run(Gpu& gpu, MetalFrameGenerator& gen, const std::vector<const Image*>& frames) {
  RunResult r;
  REQUIRE(frames.size() >= 2);
  @autoreleasepool {
    const MTLTextureUsage usage = MetalFrameGenerator::kTextureUsage;
    std::vector<id<MTLTexture>> textures;
    for (const Image* f : frames) textures.push_back(gpu.Upload(*f, usage));
    id<MTLTexture> to = gpu.Texture(frames.back()->w, frames.back()->h, MTLPixelFormatRGBA8Unorm, usage);
    for (size_t k = 1; k < textures.size(); ++k) {
      id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
      const int slot = gen.Encode(cb, textures[k - 1], textures[k], to, k == 1);
      REQUIRE(slot >= 0);
      [cb commit];
      [cb waitUntilCompleted];
      REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
      REQUIRE(cb.error == nil);
      r.scene_cut = gen.SceneCut(slot);
      r.gpu_ms = (cb.GPUEndTime - cb.GPUStartTime) * 1000.0;
    }
    r.out = Gpu::Download(to);
    for (id<MTLTexture> t : textures) [t release];
    [to release];
  }
  return r;
}

using Backend = MetalFrameGenerator::Backend;
const char* Name(Backend b) { return b == Backend::kMetalFX ? "metalfx" : "compute"; }

// Each test runs on both backends; MetalFX only where it is supported.
Backend PickBackend(Gpu& gpu) {
  const Backend b = GENERATE(Backend::kCompute, Backend::kMetalFX);
  if (b == Backend::kMetalFX && !MetalFrameGenerator::MetalFXSupported(gpu.device)) {
    SKIP("MTLFXFrameInterpolator not available on this OS or device");
  }
  return b;
}

// A steady pan by (dx, dy) per frame of a textured scene: three frames of history, prev, curr and the true midpoint
// of prev and curr.
struct Pan {
  std::vector<Image> frames;  // ..., prev, curr
  Image mid;
  const Image& prev() const { return frames[frames.size() - 2]; }
  const Image& curr() const { return frames.back(); }
  std::vector<const Image*> Stream() const {
    std::vector<const Image*> v;
    for (const Image& f : frames) v.push_back(&f);
    return v;
  }
};
Pan MakePan(uint32_t w, uint32_t h, int dx, int dy, uint32_t seed = 1) {
  constexpr int kHistory = 3, kMargin = 112;  // up to 32 px per frame
  const Image big = Pattern(w + 2 * kMargin, h + 2 * kMargin, seed);
  // Content moves by (dx, dy) per frame: frame k+1 (x) = frame k (x - d).
  auto at = [&](int sx, int sy) { return Crop(big, uint32_t(kMargin + sx), uint32_t(kMargin + sy), w, h); };
  Pan pan;
  for (int k = -kHistory; k <= 1; ++k) pan.frames.push_back(at(-k * dx, -k * dy));
  pan.mid = at(-dx / 2, -dy / 2);
  return pan;
}

void CheckPan(int dx, int dy) {
  Gpu gpu;
  REQUIRE(gpu.device);
  const Backend backend = PickBackend(gpu);
  MetalFrameGenerator gen(gpu.device, backend);
  std::string error;
  REQUIRE(gen.Initialize(&error));
  const Pan pan = MakePan(1280, 720, dx, dy);
  const RunResult r = Run(gpu, gen, pan.Stream());
  const Image blend = Blend(pan.prev(), pan.curr());
  const double mae = Mae(r.out, pan.mid), mae_blend = Mae(blend, pan.mid);
  std::printf("[frame-gen test] %s pan (%+d, %+d) 1280x720: MAE %.3f (PSNR %.2f dB) vs 50/50 blend MAE %.3f (PSNR "
              "%.2f dB); scene cut %d\n",
              Name(backend), dx, dy, mae, Psnr(Mse(r.out, pan.mid)), mae_blend, Psnr(Mse(blend, pan.mid)),
              int(r.scene_cut));
  CHECK(gen.backend() == backend);
  CHECK_FALSE(r.scene_cut);
  CHECK(mae < 2.0);
  CHECK(mae < 0.2 * mae_blend);
}

}  // namespace

TEST_CASE("Frame generation: horizontal 32 px pan matches the true midpoint", "[gpu][frame_gen]") { CheckPan(32, 0); }

TEST_CASE("Frame generation: diagonal (+16, -12) motion", "[gpu][frame_gen]") { CheckPan(16, -12); }

TEST_CASE("Frame generation: scene cut outputs curr exactly", "[gpu][frame_gen]") {
  Gpu gpu;
  const Backend backend = PickBackend(gpu);
  MetalFrameGenerator gen(gpu.device, backend);
  std::string error;
  REQUIRE(gen.Initialize(&error));
  const Pan before = MakePan(1280, 720, 8, 0, 11);
  const Image cut = Pattern(1280, 720, 29);
  std::vector<const Image*> stream = before.Stream();
  stream.back() = &cut;  // the pan, then a cut to an unrelated scene
  const RunResult r = Run(gpu, gen, stream);
  const double mae = Mae(r.out, cut);
  std::printf("[frame-gen test] %s scene cut: detected %d, MAE vs curr %.3f\n", Name(backend), int(r.scene_cut), mae);
  CHECK(r.scene_cut);
  CHECK(mae == 0.0);
}

TEST_CASE("Frame generation: static HUD over a panning background stays sharp", "[gpu][frame_gen]") {
  Gpu gpu;
  const Backend backend = PickBackend(gpu);
  MetalFrameGenerator gen(gpu.device, backend);
  std::string error;
  REQUIRE(gen.Initialize(&error));
  Pan pan = MakePan(1280, 720, 24, 0, 5);
  const Region hud{64, 560, 384, 656};
  std::vector<Image*> all{&pan.mid};
  for (Image& f : pan.frames) all.push_back(&f);
  for (Image* img : all) {
    for (uint32_t y = hud.y0; y < hud.y1; ++y) {
      for (uint32_t x = hud.x0; x < hud.x1; ++x) {
        // A bright box with dark "text" strokes.
        const bool stroke = (y - hud.y0) % 24 >= 8 && (y - hud.y0) % 24 < 14 && (x - hud.x0) % 18 < 11;
        uint8_t* p = img->at(x, y);
        p[0] = stroke ? 20 : 250;
        p[1] = stroke ? 24 : 240;
        p[2] = stroke ? 30 : 200;
      }
    }
  }
  const RunResult r = Run(gpu, gen, pan.Stream());
  const Image blend = Blend(pan.prev(), pan.curr());
  const Region near_hud{hud.x0 - 32, hud.y0 - 32, hud.x1 + 32, hud.y1 + 32};
  const double hud_mae = Mae(r.out, pan.curr(), &hud);
  const double bg_mae = Mae(r.out, pan.mid, nullptr, &near_hud), bg_blend = Mae(blend, pan.mid, nullptr, &near_hud);
  const double edge_mae = Mae(r.out, pan.mid, &near_hud, &hud);
  std::printf("[frame-gen test] %s HUD: HUD MAE vs curr %.3f; background MAE %.3f vs blend %.3f; 32 px around the "
              "HUD MAE %.3f vs blend %.3f\n",
              Name(backend), hud_mae, bg_mae, bg_blend, edge_mae, Mae(blend, pan.mid, &near_hud, &hud));
  CHECK(hud_mae < 2.0);
  CHECK(bg_mae < 0.2 * bg_blend);
}

TEST_CASE("Frame generation: 1280x720 GPU time", "[gpu][frame_gen][perf]") {
  Gpu gpu;
  const Backend backend = PickBackend(gpu);
  MetalFrameGenerator gen(gpu.device, backend);
  std::string error;
  REQUIRE(gen.Initialize(&error));
  const Pan pan = MakePan(1280, 720, 32, 0);
  const MTLTextureUsage usage = MetalFrameGenerator::kTextureUsage;
  id<MTLTexture> tp = gpu.Upload(pan.prev(), usage), tc = gpu.Upload(pan.curr(), usage);
  id<MTLTexture> to = gpu.Texture(1280, 720, MTLPixelFormatRGBA8Unorm, usage);
  std::vector<double> ms;
  for (int frame = 0; frame < 120; ++frame) {
    @autoreleasepool {
      // prev, curr, prev, ...: each call's prev is the previous call's curr, as in a stream.
      id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
      REQUIRE(gen.Encode(cb, (frame & 1) ? tc : tp, (frame & 1) ? tp : tc, to, frame == 0) >= 0);
      [cb commit];
      [cb waitUntilCompleted];
      REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
      if (frame >= 20) ms.push_back((cb.GPUEndTime - cb.GPUStartTime) * 1000.0);
    }
  }
  std::ranges::sort(ms);
  double mean = 0.0;
  for (double v : ms) mean += v;
  mean /= double(ms.size());
  std::printf("[frame-gen test] %s 1280x720 GPU time over %zu frames: mean %.3f ms, median %.3f ms, min %.3f ms, "
              "p95 %.3f ms; scratch %.2f MiB on %s\n",
              Name(backend), ms.size(), mean, ms[ms.size() / 2], ms.front(), ms[ms.size() * 95 / 100],
              double(gen.AllocatedBytes()) / (1024.0 * 1024.0), gpu.device.name.UTF8String);
  // The 2 ms budget is the compute backend's (the default); MetalFX's time is reported only.
  if (backend == Backend::kCompute) CHECK(ms[ms.size() / 2] < 2.0);
  [tp release];
  [tc release];
  [to release];
}

TEST_CASE("Frame generation: lazy allocation, resize and release", "[gpu][frame_gen]") {
  Gpu gpu;
  const Backend backend = PickBackend(gpu);
  MetalFrameGenerator gen(gpu.device, backend);
  CHECK(gen.AllocatedBytes() == 0);  // constructing (frame generation on but no frame yet) allocates nothing
  std::string error;
  REQUIRE(gen.Initialize(&error));
  CHECK(gen.AllocatedBytes() == 0);

  const Pan big = MakePan(1280, 720, 32, 0);
  const RunResult r1 = Run(gpu, gen, big.Stream());
  const size_t bytes_720p = gen.AllocatedBytes();
  CHECK(bytes_720p > 0);
  CHECK(Mae(r1.out, big.mid) < 2.0);

  // Resize mid-stream: scratch follows the new size and the output is still right.
  const Pan small = MakePan(640, 360, 16, 8, 3);
  const RunResult r2 = Run(gpu, gen, small.Stream());
  CHECK(gen.AllocatedBytes() > 0);
  CHECK(gen.AllocatedBytes() < bytes_720p);
  const double small_mae = Mae(r2.out, small.mid), small_blend = Mae(Blend(small.prev(), small.curr()), small.mid);
  std::printf("[frame-gen test] %s resize to 640x360 pan (+16, +8): MAE %.3f vs blend %.3f; scratch %zu -> %zu "
              "bytes\n",
              Name(backend), small_mae, small_blend, bytes_720p, gen.AllocatedBytes());
  CHECK(small_mae < 0.25 * small_blend);

  // Odd size.
  const Pan odd = MakePan(333, 211, 6, -4, 9);
  const RunResult r3 = Run(gpu, gen, odd.Stream());
  CHECK(Mae(r3.out, odd.mid) < 0.5 * Mae(Blend(odd.prev(), odd.curr()), odd.mid));

  // Turning off frees everything.
  gen.Release();
  CHECK(gen.AllocatedBytes() == 0);

  // Mismatched inputs are refused without allocating.
  @autoreleasepool {
    id<MTLTexture> a = gpu.Texture(64, 64), b = gpu.Texture(32, 32);
    id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
    CHECK(gen.Encode(cb, a, b, a) == -1);
    CHECK(gen.AllocatedBytes() == 0);
    [a release];
    [b release];
  }
}
