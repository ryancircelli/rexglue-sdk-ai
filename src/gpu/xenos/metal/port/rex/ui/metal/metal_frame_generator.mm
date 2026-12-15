// SPDX-License-Identifier: BSD-3-Clause
// metal_frame_generator.mm - see metal_frame_generator.h. Manual reference counting.

#include "rex/ui/metal/metal_frame_generator.h"

#include <algorithm>
#include <tuple>
#include <utility>
#include <vector>

#if __has_include(<MetalFX/MTLFXFrameInterpolator.h>) && !TARGET_OS_SIMULATOR
#import <MetalFX/MetalFX.h>
#define FG_METALFX 1
#else
#define FG_METALFX 0
#endif

namespace rex::gpu::v10::metal {

namespace {

// Tuning, in normalised luma (0..1) and full-resolution pixels.
constexpr float kLambdaCoarse = 0.002f;  // pull towards zero motion at 1/8 (flat areas)
constexpr float kLambda = 0.004f;        // pull towards the coarser level's vector, per pixel of difference
constexpr float kBadCost = 0.06f;        // a best match still this poor counts towards a scene cut
constexpr float kCutFraction = 0.5f;     // of the 1/2-resolution pixels
constexpr float kStaticEps = 2.5f / 255.0f;
constexpr float kOcclusionTau = 2.0f;  // forward-backward mismatch (pixels) at which a sample's weight halves

struct FlowParams {
  float lambda;
  float bad_cost;
  uint32_t count_bad;
};

struct SynthParams {
  float flow_scale;
  uint32_t cut_threshold;
  float static_eps;
  float occlusion_tau;
};

const char kSource[] = R"msl(
#include <metal_stdlib>
using namespace metal;

constexpr sampler kLinear(coord::pixel, address::clamp_to_edge, filter::linear);

struct FlowParams { float lambda; float bad_cost; uint count_bad; };
struct SynthParams { float flow_scale; uint cut_threshold; float static_eps; float occlusion_tau; };

// 13 taps over a 5x5 window: a stride-2 3x3 grid plus the inner diagonals.
constant int2 kTaps[13] = {int2(-2, -2), int2(0, -2), int2(2, -2), int2(-1, -1), int2(1, -1), int2(-2, 0), int2(0, 0),
                           int2(2, 0), int2(-1, 1), int2(1, 1), int2(-2, 2), int2(0, 2), int2(2, 2)};

inline float Med3(float a, float b, float c) { return max(min(a, b), min(max(a, b), c)); }

// Exact median of 9: sort each row of three, then the median of (largest minimum, median of medians, smallest
// maximum).
inline float Median9(thread float* v) {
  float lo = -INFINITY, hi = INFINITY, mids[3];
  for (int r = 0; r < 3; ++r) {
    const float a = v[r * 3], b = v[r * 3 + 1], c = v[r * 3 + 2];
    lo = max(lo, min(a, min(b, c)));
    hi = min(hi, max(a, max(b, c)));
    mids[r] = Med3(a, b, c);
  }
  return Med3(lo, Med3(mids[0], mids[1], mids[2]), hi);
}

inline int2 MaxCoord(texture2d<float> t) { return int2(t.get_width(), t.get_height()) - 1; }

inline float Luma(float4 c) { return dot(c.rgb, float3(0.299f, 0.587f, 0.114f)); }

// Largest colour channel difference.
inline float Diff(float4 a, float4 b) {
  const float3 d = abs(a.rgb - b.rgb);
  return max(d.r, max(d.g, d.b));
}

kernel void fg_down_rgb(texture2d<float> prev [[texture(0)]], texture2d<float> curr [[texture(1)]],
                        texture2d<float, access::write> prev_out [[texture(2)]],
                        texture2d<float, access::write> curr_out [[texture(3)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= prev_out.get_width() || gid.y >= prev_out.get_height()) return;
  const float2 c = float2(gid) * 2.0f + 1.0f;  // the shared corner of the 2x2 block: one tap averages it
  prev_out.write(float4(Luma(prev.sample(kLinear, c))), gid);
  curr_out.write(float4(Luma(curr.sample(kLinear, c))), gid);
}

kernel void fg_down_r(texture2d<float> prev [[texture(0)]], texture2d<float> curr [[texture(1)]],
                      texture2d<float, access::write> prev_out [[texture(2)]],
                      texture2d<float, access::write> curr_out [[texture(3)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= prev_out.get_width() || gid.y >= prev_out.get_height()) return;
  const float2 c = float2(gid) * 2.0f + 1.0f;
  prev_out.write(float4(prev.sample(kLinear, c).r), gid);
  curr_out.write(float4(curr.sample(kLinear, c).r), gid);
}

// Median of the coarser level's 3x3 around this pixel, in this level's pixels.
inline float2 Predict(texture2d<float> coarse, uint2 gid) {
  const int2 c = int2(gid / 2), m = MaxCoord(coarse);
  float x[9], y[9];
  for (int j = 0; j < 3; ++j) {
    for (int i = 0; i < 3; ++i) {
      const float2 v = coarse.read(uint2(clamp(c + int2(i - 1, j - 1), int2(0), m))).xy;
      x[j * 3 + i] = v.x;
      y[j * 3 + i] = v.y;
    }
  }
  return float2(Median9(x), Median9(y)) * 2.0f;
}

// Best vector within +-R of round(pred) for pixel pos of a in b. SUB (R == 1): sub-pixel parabola fit on the raw
// costs around the best vector. best_raw: its mean absolute difference.
template <int R, bool SUB>
inline float2 Match(texture2d<float> a, texture2d<float> b, int2 pos, float2 pred, float lambda,
                    thread float& best_raw) {
  const int2 ma = MaxCoord(a), mb = MaxCoord(b);
  float av[13];
  for (int t = 0; t < 13; ++t) av[t] = a.read(uint2(clamp(pos + kTaps[t], int2(0), ma))).r;
  const int2 center = int2(rint(pred));
  float raw_costs[9];
  float best = INFINITY;
  int2 best_v = center;
  best_raw = 0.0f;
  for (int dy = -R; dy <= R; ++dy) {
    for (int dx = -R; dx <= R; ++dx) {
      const int2 v = center + int2(dx, dy);
      float raw = 0.0f;
      for (int t = 0; t < 13; ++t) raw += abs(av[t] - b.read(uint2(clamp(pos + v + kTaps[t], int2(0), mb))).r);
      raw *= 1.0f / 13.0f;
      const float cost = raw + lambda * (abs(float(v.x) - pred.x) + abs(float(v.y) - pred.y));
      if (SUB) raw_costs[(dy + 1) * 3 + dx + 1] = raw;
      if (cost < best) {
        best = cost;
        best_raw = raw;
        best_v = v;
      }
    }
  }
  float2 flow = float2(best_v);
  if (SUB) {
    const int2 k = best_v - center + 1;  // 0..2 inside the 3x3 window
    if (k.x == 1) {
      const float l = raw_costs[k.y * 3], m = raw_costs[k.y * 3 + 1], r = raw_costs[k.y * 3 + 2];
      const float d = l - 2.0f * m + r;
      if (d > 1e-5f) flow.x += clamp(0.5f * (l - r) / d, -0.5f, 0.5f);
    }
    if (k.y == 1) {
      const float u = raw_costs[k.x], m = raw_costs[3 + k.x], dn = raw_costs[6 + k.x];
      const float d = u - 2.0f * m + dn;
      if (d > 1e-5f) flow.y += clamp(0.5f * (u - dn) / d, -0.5f, 0.5f);
    }
  }
  return flow;
}

kernel void fg_flow_coarse(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]],
                           texture2d<float, access::write> out [[texture(2)]], constant FlowParams& p [[buffer(0)]],
                           uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= out.get_width() || gid.y >= out.get_height()) return;
  float raw;
  out.write(float4(Match<5, false>(a, b, int2(gid), float2(0.0f), p.lambda, raw), 0.0f, 0.0f), gid);
}

kernel void fg_flow_mid(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]],
                        texture2d<float> coarse [[texture(2)]], texture2d<float, access::write> out [[texture(3)]],
                        constant FlowParams& p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= out.get_width() || gid.y >= out.get_height()) return;
  float raw;
  out.write(float4(Match<2, false>(a, b, int2(gid), Predict(coarse, gid), p.lambda, raw), 0.0f, 0.0f), gid);
}

// count_bad (the backward pass): also counts pixels whose match is poor or disagrees with the forward flow
// (`other`) by more than a pixel; unrelated frames do both, real motion neither, whatever the brightness.
kernel void fg_flow_fine(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]],
                         texture2d<float> coarse [[texture(2)]], texture2d<float, access::write> out [[texture(3)]],
                         texture2d<float> other [[texture(4)]], constant FlowParams& p [[buffer(0)]],
                         device atomic_uint* bad [[buffer(1)]], uint2 gid [[thread_position_in_grid]]) {
  uint is_bad = 0;
  if (gid.x < out.get_width() && gid.y < out.get_height()) {
    float raw;
    const float2 flow = Match<1, true>(a, b, int2(gid), Predict(coarse, gid), p.lambda, raw);
    out.write(float4(flow, 0.0f, 0.0f), gid);
    if (p.count_bad) {
      const int2 t = clamp(int2(rint(float2(gid) + flow)), int2(0), MaxCoord(other));
      is_bad = raw > p.bad_cost || length(flow + other.read(uint2(t)).xy) > 1.0f ? 1u : 0u;
    }
  }
  if (p.count_bad) {
    const uint n = simd_sum(is_bad);
    if (simd_is_first() && n) atomic_fetch_add_explicit(bad, n, memory_order_relaxed);
  }
}

kernel void fg_median(texture2d<float> fwd [[texture(0)]], texture2d<float> bwd [[texture(1)]],
                      texture2d<float, access::write> fwd_out [[texture(2)]],
                      texture2d<float, access::write> bwd_out [[texture(3)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= fwd_out.get_width() || gid.y >= fwd_out.get_height()) return;
  const int2 m = MaxCoord(fwd);
  float fx[9], fy[9], bx[9], by[9];
  for (int j = 0; j < 3; ++j) {
    for (int i = 0; i < 3; ++i) {
      const uint2 s = uint2(clamp(int2(gid) + int2(i - 1, j - 1), int2(0), m));
      const float2 f = fwd.read(s).xy, b = bwd.read(s).xy;
      fx[j * 3 + i] = f.x;
      fy[j * 3 + i] = f.y;
      bx[j * 3 + i] = b.x;
      by[j * 3 + i] = b.y;
    }
  }
  fwd_out.write(float4(Median9(fx), Median9(fy), 0.0f, 0.0f), gid);
  bwd_out.write(float4(Median9(bx), Median9(by), 0.0f, 0.0f), gid);
}

// Flow at full-resolution position x, in full-resolution pixels.
inline float2 FlowAt(texture2d<float> flow, float2 x, float s) { return flow.sample(kLinear, x / s).xy * s; }

inline bool Inside(float2 x, float2 size) { return all(x >= 0.0f) && all(x <= size); }

// Scene cut, or static here and in most of the 3x3 (4 of 9 still holds at the corner of a static box, e.g. a HUD):
// the output is curr exactly.
inline bool KeepCurr(texture2d<float> prev, texture2d<float> curr, float4 c, uint2 gid, constant SynthParams& p,
                     device const uint* cut) {
  if (cut[0] > p.cut_threshold) return true;
  if (Diff(c, prev.read(gid)) >= p.static_eps) return false;
  const int2 m = int2(curr.get_width(), curr.get_height()) - 1;
  int n = 0;
  for (int j = -1; j <= 1; ++j) {
    for (int i = -1; i <= 1; ++i) {
      const uint2 s = uint2(clamp(int2(gid) + int2(i, j), int2(0), m));
      n += Diff(curr.read(s), prev.read(s)) < p.static_eps ? 1 : 0;
    }
  }
  return n >= 4;
}

kernel void fg_synth(texture2d<float> prev [[texture(0)]], texture2d<float> curr [[texture(1)]],
                     texture2d<float> fwd [[texture(2)]], texture2d<float> bwd [[texture(3)]],
                     texture2d<float, access::write> out [[texture(4)]], constant SynthParams& p [[buffer(0)]],
                     device const uint* cut [[buffer(1)]], uint2 gid [[thread_position_in_grid]]) {
  const uint w = out.get_width(), h = out.get_height();
  if (gid.x >= w || gid.y >= h) return;
  const float4 c = curr.read(gid);
  if (KeepCurr(prev, curr, c, gid, p, cut)) {
    out.write(c, gid);
    return;
  }
  const float s = p.flow_scale;
  const float2 x = float2(gid) + 0.5f;
  // p_prev + F(p_prev) / 2 = x and q_curr + B(q_curr) / 2 = x, by fixed-point iteration.
  float2 pp = x, qq = x;
  for (int i = 0; i < 3; ++i) {
    pp = x - 0.5f * FlowAt(fwd, pp, s);
    qq = x - 0.5f * FlowAt(bwd, qq, s);
  }
  const float2 fp = FlowAt(fwd, pp, s), bq = FlowAt(bwd, qq, s);
  const float miss_p = length(fp + FlowAt(bwd, pp + fp, s));  // pp has no match in curr: covered there
  const float miss_q = length(bq + FlowAt(fwd, qq + bq, s));  // qq has no match in prev: was hidden there
  const float2 size = float2(w, h);
  const float tau2 = p.occlusion_tau * p.occlusion_tau;
  const float w_prev = (Inside(pp, size) ? 1.0f / (1.0f + miss_q * miss_q / tau2) : 0.0f) + 1e-3f;
  const float w_curr = (Inside(qq, size) ? 1.0f / (1.0f + miss_p * miss_p / tau2) : 0.0f) + 1e-3f;
  out.write((prev.sample(kLinear, pp) * w_prev + curr.sample(kLinear, qq) * w_curr) / (w_prev + w_curr), gid);
}

kernel void fg_motion(texture2d<float> bwd [[texture(0)]], texture2d<float, access::write> out [[texture(1)]],
                      constant SynthParams& p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= out.get_width() || gid.y >= out.get_height()) return;
  out.write(float4(FlowAt(bwd, float2(gid) + 0.5f, p.flow_scale), 0.0f, 0.0f), gid);
}

// After MetalFX: the same scene-cut and static-pixel rules as fg_synth; other pixels keep its output.
kernel void fg_fixup(texture2d<float> prev [[texture(0)]], texture2d<float> curr [[texture(1)]],
                     texture2d<float, access::write> out [[texture(2)]], constant SynthParams& p [[buffer(0)]],
                     device const uint* cut [[buffer(1)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= out.get_width() || gid.y >= out.get_height()) return;
  const float4 c = curr.read(gid);
  if (KeepCurr(prev, curr, c, gid, p, cut)) out.write(c, gid);
}
)msl";

}  // namespace

bool MetalFrameGenerator::MetalFXSupported(id<MTLDevice> device) {
#if FG_METALFX
  if (@available(macOS 26.0, iOS 26.0, *)) {
    return device && [MTLFXFrameInterpolatorDescriptor supportsDevice:device];
  }
#endif
  (void)device;
  return false;
}

MetalFrameGenerator::MetalFrameGenerator(id<MTLDevice> device, Backend backend)
    : device_([device retain]), backend_(MetalFXSupported(device) ? backend : Backend::kCompute) {}

MetalFrameGenerator::~MetalFrameGenerator() {
  Release();
  for (id<MTLComputePipelineState>* p :
       {&down_rgb_, &down_r_, &flow_coarse_, &flow_mid_, &flow_fine_, &median_, &synth_, &motion_, &fixup_}) {
    [*p release];
    *p = nil;
  }
  [device_ release];
}

bool MetalFrameGenerator::Initialize(std::string* error) {
  if (synth_) return true;
  if (!device_) {
    if (error) *error = "no Metal device";
    return false;
  }
  @autoreleasepool {
    MTLCompileOptions* options = [[MTLCompileOptions alloc] init];
    options.languageVersion = MTLLanguageVersion2_4;
    NSError* ns_error = nil;
    id<MTLLibrary> library = [device_ newLibraryWithSource:@(kSource) options:options error:&ns_error];
    [options release];
    if (!library) {
      if (error) *error = ns_error ? ns_error.localizedDescription.UTF8String : "shader compile failed";
      return false;
    }
    bool ok = true;
    auto make = [&](const char* name) -> id<MTLComputePipelineState> {
      id<MTLFunction> function = [library newFunctionWithName:@(name)];
      id<MTLComputePipelineState> pipeline =
          function ? [device_ newComputePipelineStateWithFunction:function error:&ns_error] : nil;
      [function release];
      if (!pipeline && ok) {
        ok = false;
        if (error) *error = std::string(name) + ": " + (ns_error ? ns_error.localizedDescription.UTF8String : "missing");
      }
      return pipeline;
    };
    down_rgb_ = make("fg_down_rgb");
    down_r_ = make("fg_down_r");
    flow_coarse_ = make("fg_flow_coarse");
    flow_mid_ = make("fg_flow_mid");
    flow_fine_ = make("fg_flow_fine");
    median_ = make("fg_median");
    motion_ = make("fg_motion");
    fixup_ = make("fg_fixup");
    synth_ = ok ? make("fg_synth") : nil;  // last: synth_ != nil means all of them were made
    [library release];
    return synth_ != nil;
  }
}

void MetalFrameGenerator::Release() {
  for (int l = 0; l < kLevels; ++l) {
    for (id<MTLTexture>* t : {&luma_prev_[l], &luma_curr_[l], &flow_fwd_[l], &flow_bwd_[l]}) {
      [*t release];
      *t = nil;
    }
  }
  for (id<MTLTexture>* t : {&final_fwd_, &final_bwd_, &fx_motion_, &fx_depth_}) {
    [*t release];
    *t = nil;
  }
  [cut_counters_ release];
  cut_counters_ = nil;
  [fx_ release];
  fx_ = nil;
  fx_format_ = MTLPixelFormatInvalid;
  width_ = height_ = 0;
  allocated_bytes_ = 0;
}

size_t MetalFrameGenerator::AllocatedBytes() const { return allocated_bytes_; }

namespace {

id<MTLTexture> NewTexture(id<MTLDevice> device, MTLPixelFormat format, uint32_t width, uint32_t height,
                          MTLTextureUsage usage, MTLStorageMode storage, size_t* bytes) {
  MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                               width:width
                                                                              height:height
                                                                           mipmapped:NO];
  d.usage = usage;
  d.storageMode = storage;
  id<MTLTexture> t = [device newTextureWithDescriptor:d];
  if (t) *bytes += t.allocatedSize;
  return t;
}

}  // namespace

bool MetalFrameGenerator::EnsureScratch(uint32_t width, uint32_t height) {
  if (cut_counters_ && width == width_ && height == height_) return true;
  Release();
  constexpr MTLTextureUsage kRW = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  bool ok = true;
  auto make = [&](MTLPixelFormat format, uint32_t w, uint32_t h) {
    id<MTLTexture> t = NewTexture(device_, format, w, h, kRW, MTLStorageModePrivate, &allocated_bytes_);
    ok = ok && t;
    return t;
  };
  @autoreleasepool {
    uint32_t w = width, h = height;
    for (int l = 0; l < kLevels; ++l) {
      w = (w + 1) / 2;
      h = (h + 1) / 2;
      luma_prev_[l] = make(MTLPixelFormatR16Float, w, h);
      luma_curr_[l] = make(MTLPixelFormatR16Float, w, h);
      flow_fwd_[l] = make(MTLPixelFormatRG16Float, w, h);
      flow_bwd_[l] = make(MTLPixelFormatRG16Float, w, h);
    }
    final_fwd_ = make(MTLPixelFormatRG16Float, (width + 1) / 2, (height + 1) / 2);
    final_bwd_ = make(MTLPixelFormatRG16Float, (width + 1) / 2, (height + 1) / 2);
  }
  cut_counters_ = [device_ newBufferWithLength:kSlots * sizeof(uint32_t) options:MTLResourceStorageModeShared];
  if (cut_counters_) {
    std::fill_n(static_cast<uint32_t*>(cut_counters_.contents), kSlots, 0u);
    allocated_bytes_ += cut_counters_.allocatedSize;
  }
  if (!ok || !cut_counters_) {
    Release();
    return false;
  }
  width_ = width;
  height_ = height;
  return true;
}

bool MetalFrameGenerator::EnsureMetalFX(MTLPixelFormat format, uint32_t width, uint32_t height) {
#if FG_METALFX
  if (@available(macOS 26.0, iOS 26.0, *)) {
    if (fx_ && fx_format_ == format) return true;
    [fx_ release];
    fx_ = nil;
    @autoreleasepool {
      MTLFXFrameInterpolatorDescriptor* desc = [[MTLFXFrameInterpolatorDescriptor alloc] init];
      desc.colorTextureFormat = format;
      desc.outputTextureFormat = format;
      desc.depthTextureFormat = MTLPixelFormatR32Float;
      desc.motionTextureFormat = MTLPixelFormatRG16Float;
      desc.inputWidth = desc.outputWidth = width;
      desc.inputHeight = desc.outputHeight = height;
      id<MTLFXFrameInterpolator> fx = [desc newFrameInterpolatorWithDevice:device_];
      [desc release];
      if (!fx) return false;
      fx_ = fx;
      fx_format_ = format;
      if (!fx_motion_) {
        fx_motion_ = NewTexture(device_, MTLPixelFormatRG16Float, width, height,
                                fx.motionTextureUsage | MTLTextureUsageShaderWrite, MTLStorageModePrivate,
                                &allocated_bytes_);
        // Colour only: a flat depth (reversed z, a plane about 10 units away).
        fx_depth_ = NewTexture(device_, MTLPixelFormatR32Float, width, height, fx.depthTextureUsage,
                               MTLStorageModeShared, &allocated_bytes_);
        if (fx_depth_) {
          const std::vector<float> flat(size_t(width) * height, 0.01f);
          [fx_depth_ replaceRegion:MTLRegionMake2D(0, 0, width, height)
                       mipmapLevel:0
                         withBytes:flat.data()
                       bytesPerRow:width * sizeof(float)];
        }
      }
      return fx_motion_ && fx_depth_;
    }
  }
#endif
  (void)format;
  (void)width;
  (void)height;
  return false;
}

void MetalFrameGenerator::Dispatch(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline,
                                   uint32_t width, uint32_t height) {
  const NSUInteger tw = pipeline.threadExecutionWidth;
  const NSUInteger th = std::max<NSUInteger>(1, std::min<NSUInteger>(8, pipeline.maxTotalThreadsPerThreadgroup / tw));
  [encoder setComputePipelineState:pipeline];
  [encoder dispatchThreads:MTLSizeMake(width, height, 1) threadsPerThreadgroup:MTLSizeMake(tw, th, 1)];
}

int MetalFrameGenerator::Encode(id<MTLCommandBuffer> command_buffer, id<MTLTexture> prev, id<MTLTexture> curr,
                                id<MTLTexture> out, bool reset_history, float delta_time) {
  if (!synth_ || !command_buffer || !prev || !curr || !out || prev.width != curr.width ||
      prev.height != curr.height || out.width != curr.width || out.height != curr.height) {
    return -1;
  }
  const uint32_t width = uint32_t(curr.width), height = uint32_t(curr.height);
  if (!EnsureScratch(width, height)) return -1;
  bool use_fx = backend_ == Backend::kMetalFX;
  if (use_fx && !EnsureMetalFX(curr.pixelFormat, width, height)) {
    backend_ = Backend::kCompute;
    use_fx = false;
  }
  const int slot = int(encodes_++ % kSlots);
  const NSUInteger cut_offset = NSUInteger(slot) * sizeof(uint32_t);

  id<MTLBlitCommandEncoder> blit = [command_buffer blitCommandEncoder];
  [blit fillBuffer:cut_counters_ range:NSMakeRange(cut_offset, sizeof(uint32_t)) value:0];
  [blit endEncoding];

  id<MTLComputeCommandEncoder> encoder = [command_buffer computeCommandEncoder];
  auto level_size = [](id<MTLTexture> t) { return std::make_pair(uint32_t(t.width), uint32_t(t.height)); };
  for (int l = 0; l < kLevels; ++l) {
    [encoder setTexture:l ? luma_prev_[l - 1] : prev atIndex:0];
    [encoder setTexture:l ? luma_curr_[l - 1] : curr atIndex:1];
    [encoder setTexture:luma_prev_[l] atIndex:2];
    [encoder setTexture:luma_curr_[l] atIndex:3];
    const auto [w, h] = level_size(luma_prev_[l]);
    Dispatch(encoder, l ? down_r_ : down_rgb_, w, h);
  }
  // Forward: a = prev, b = curr. Backward: the other way round; it also counts scene-cut evidence.
  for (int dir = 0; dir < 2; ++dir) {
    id<MTLTexture>* const a = dir ? luma_curr_ : luma_prev_;
    id<MTLTexture>* const b = dir ? luma_prev_ : luma_curr_;
    id<MTLTexture>* const flow = dir ? flow_bwd_ : flow_fwd_;
    FlowParams params = {kLambdaCoarse, kBadCost, 0};
    [encoder setTexture:a[2] atIndex:0];
    [encoder setTexture:b[2] atIndex:1];
    [encoder setTexture:flow[2] atIndex:2];
    [encoder setBytes:&params length:sizeof(params) atIndex:0];
    auto [w, h] = level_size(flow[2]);
    Dispatch(encoder, flow_coarse_, w, h);

    params.lambda = kLambda;
    [encoder setTexture:a[1] atIndex:0];
    [encoder setTexture:b[1] atIndex:1];
    [encoder setTexture:flow[2] atIndex:2];
    [encoder setTexture:flow[1] atIndex:3];
    [encoder setBytes:&params length:sizeof(params) atIndex:0];
    std::tie(w, h) = level_size(flow[1]);
    Dispatch(encoder, flow_mid_, w, h);

    params.count_bad = dir == 1;
    [encoder setTexture:a[0] atIndex:0];
    [encoder setTexture:b[0] atIndex:1];
    [encoder setTexture:flow[1] atIndex:2];
    [encoder setTexture:flow[0] atIndex:3];
    // The forward flow is done by the backward pass; the forward pass does not read slot 4.
    [encoder setTexture:dir ? flow_fwd_[0] : flow_bwd_[1] atIndex:4];
    [encoder setBytes:&params length:sizeof(params) atIndex:0];
    [encoder setBuffer:cut_counters_ offset:cut_offset atIndex:1];
    std::tie(w, h) = level_size(flow[0]);
    Dispatch(encoder, flow_fine_, w, h);
  }
  [encoder setTexture:flow_fwd_[0] atIndex:0];
  [encoder setTexture:flow_bwd_[0] atIndex:1];
  [encoder setTexture:final_fwd_ atIndex:2];
  [encoder setTexture:final_bwd_ atIndex:3];
  const auto [lw, lh] = level_size(final_fwd_);
  Dispatch(encoder, median_, lw, lh);

  const SynthParams synth = {2.0f, uint32_t(float(lw) * float(lh) * kCutFraction), kStaticEps, kOcclusionTau};
  cut_threshold_ = synth.cut_threshold;
  [encoder setBytes:&synth length:sizeof(synth) atIndex:0];
  [encoder setBuffer:cut_counters_ offset:cut_offset atIndex:1];
  if (!use_fx) {
    [encoder setTexture:prev atIndex:0];
    [encoder setTexture:curr atIndex:1];
    [encoder setTexture:final_fwd_ atIndex:2];
    [encoder setTexture:final_bwd_ atIndex:3];
    [encoder setTexture:out atIndex:4];
    Dispatch(encoder, synth_, width, height);
    [encoder endEncoding];
    return slot;
  }
  [encoder setTexture:final_bwd_ atIndex:0];
  [encoder setTexture:fx_motion_ atIndex:1];
  Dispatch(encoder, motion_, width, height);
  [encoder endEncoding];
#if FG_METALFX
  if (@available(macOS 26.0, iOS 26.0, *)) {
    id<MTLFXFrameInterpolator> fx = (id<MTLFXFrameInterpolator>)fx_;
    fx.colorTexture = curr;
    fx.prevColorTexture = prev;
    fx.motionTexture = fx_motion_;  // curr -> prev in pixels, MetalFX's convention at scale 1
    fx.depthTexture = fx_depth_;
    fx.outputTexture = out;
    fx.motionVectorScaleX = 1.0f;
    fx.motionVectorScaleY = 1.0f;
    fx.deltaTime = delta_time;
    fx.nearPlane = 0.1f;
    fx.farPlane = 5000.0f;
    fx.fieldOfView = 60.0f;
    fx.aspectRatio = float(width) / float(height);
    fx.jitterOffsetX = 0.0f;
    fx.jitterOffsetY = 0.0f;
    fx.depthReversed = YES;
    fx.shouldResetHistory = reset_history;
    fx.uiTexture = nil;
    [fx encodeToCommandBuffer:command_buffer];
  }
#else
  (void)reset_history;
  (void)delta_time;
#endif
  encoder = [command_buffer computeCommandEncoder];
  [encoder setTexture:prev atIndex:0];
  [encoder setTexture:curr atIndex:1];
  [encoder setTexture:out atIndex:2];
  [encoder setBytes:&synth length:sizeof(synth) atIndex:0];
  [encoder setBuffer:cut_counters_ offset:cut_offset atIndex:1];
  Dispatch(encoder, fixup_, width, height);
  [encoder endEncoding];
  return slot;
}

bool MetalFrameGenerator::SceneCut(int slot) const {
  if (!cut_counters_ || slot < 0 || slot >= kSlots) return false;
  return static_cast<const uint32_t*>(cut_counters_.contents)[slot] > cut_threshold_;
}

}  // namespace rex::gpu::v10::metal
