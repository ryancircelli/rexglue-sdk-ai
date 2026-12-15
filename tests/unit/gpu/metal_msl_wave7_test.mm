// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

#include <catch2/catch_test_macros.hpp>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "rex/graphics/metal/metal_msl_translator.h"
#include "rex/graphics/pipeline/shader/dxbc.h"
#include "rex/graphics/pipeline/shader/dxbc_translator.h"
#include "rex/string/buffer.h"

namespace {

using namespace rex::gpu::v10;
using namespace rex::gpu::v10::metal;

struct CfWords {
  uint32_t word0;
  uint32_t word1;
};

void AppendCfPair(std::vector<uint32_t>& ucode, CfWords a, CfWords b) {
  ucode.push_back(a.word0);
  ucode.push_back((a.word1 & 0xFFFFu) | (b.word0 << 16));
  ucode.push_back((b.word0 >> 16) | (b.word1 << 16));
}

CfWords MakeExec(uint32_t address, uint32_t count, uint32_t sequence, bool end) {
  return {address | (count << 12) | (sequence << 16),
          (1u << 11) | ((end ? 2u : 1u) << 12)};
}

CfWords MakeAlloc(uint32_t type) {
  return {0u, (type << 9) | (12u << 12)};
}

// Encodes a 96-bit Xenos ALU instruction (3 host-endian dwords).
void AppendAlu(std::vector<uint32_t>& ucode,
               uint32_t vector_opcode, uint32_t vector_dest,
               uint32_t vector_write_mask, bool export_data,
               uint32_t src1_reg, uint32_t src1_swiz, bool src1_is_temp,
               uint32_t src2_reg, uint32_t src2_swiz, bool src2_is_temp,
               uint32_t scalar_opcode = 50 /* kRetainPrev */,
               uint32_t scalar_dest = 0, uint32_t scalar_write_mask = 0,
               uint32_t src3_reg = 0, uint32_t src3_swiz = 0,
               bool src3_is_temp = true) {
  uint32_t w0 = (vector_dest & 0xFFu) | ((scalar_dest & 0x7Fu) << 8) |
                ((export_data ? 1u : 0u) << 15) |
                ((vector_write_mask & 0xFu) << 16) |
                ((scalar_write_mask & 0xFu) << 20) |
                ((scalar_opcode & 0x3Fu) << 26);
  uint32_t w1 = (src3_swiz & 0xFFu) | ((src2_swiz & 0xFFu) << 8) |
                ((src1_swiz & 0xFFu) << 16);
  uint32_t w2 = (src3_reg & 0xFFu) | ((src2_reg & 0xFFu) << 8) |
                ((src1_reg & 0xFFu) << 16) |
                ((vector_opcode & 0x1Fu) << 24) |
                ((src3_is_temp ? 1u : 0u) << 29) |
                ((src2_is_temp ? 1u : 0u) << 30) |
                ((src1_is_temp ? 1u : 0u) << 31);
  ucode.push_back(w0);
  ucode.push_back(w1);
  ucode.push_back(w2);
}

// Encodes a 96-bit Xenos 2D texture fetch (3 host-endian dwords).
void AppendTexFetch2D(std::vector<uint32_t>& ucode, uint32_t dst_reg,
                      uint32_t dst_swiz, uint32_t src_reg, uint32_t fetch_const,
                      bool computed_lod = true) {
  uint32_t w0 = 1u | ((src_reg & 0x3Fu) << 5) | ((dst_reg & 0x3Fu) << 12) |
                (1u << 19) | ((fetch_const & 0x1Fu) << 20);
  uint32_t w1 = (dst_swiz & 0xFFFu) | (3u << 12) | (3u << 14) | (3u << 16) |
                (7u << 18) | (3u << 24) | (3u << 26) |
                (computed_lod ? (1u << 28) : 0u);
  uint32_t w2 = (1u << 14);  // k2D
  ucode.push_back(w0);
  ucode.push_back(w1);
  ucode.push_back(w2);
}

// Encodes a 96-bit Xenos vertex fetch (3 host-endian dwords).
void AppendVertexFetch(std::vector<uint32_t>& ucode, uint32_t dst_reg,
                       uint32_t src_reg, uint32_t const_index, uint32_t const_sel,
                       uint32_t fmt, uint32_t offset, uint32_t stride,
                       uint32_t dst_swiz = 03210u, bool mini = false) {
  uint32_t w0 = ((src_reg & 0x3Fu) << 5) | ((dst_reg & 0x3Fu) << 12) |
                (1u << 19) | ((const_index & 0x1Fu) << 20) |
                ((const_sel & 0x3u) << 25);
  uint32_t w1 = (dst_swiz & 0xFFFu) | ((fmt & 0x3Fu) << 16) |
                ((mini ? 1u : 0u) << 30);
  uint32_t w2 = (stride & 0xFFu) | ((offset & 0x7FFFFFu) << 8);
  ucode.push_back(w0);
  ucode.push_back(w1);
  ucode.push_back(w2);
}

MslTranslationResult TranslateUcode(
    xenos::ShaderType type, const std::vector<uint32_t>& ucode,
    uint64_t mod = 0, const MslTranslatorConfig& cfg = {},
    const std::vector<MslBakedDword>& baked = {}) {
  DxbcShader shader(type, 0, ucode.data(), ucode.size(), std::endian::little);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm, true);
  DxbcShaderTranslator dxbc(ui::GraphicsProvider::GPUVendorID::kApple, true,
                            false, cfg.gamma_render_target_as_unorm8,
                            cfg.msaa_2x_supported, cfg.draw_resolution_scale_x,
                            cfg.draw_resolution_scale_y, false);
  REQUIRE(dxbc.TranslateAnalyzedShader(*shader.GetOrCreateTranslation(mod)));
  MslShaderTranslator msl(cfg);
  return msl.Translate(shader, mod, baked);
}

bool Contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

void RequireCompilesOnMetal(const std::string& source) {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      return;
    }
    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) {
      opts.languageVersion = MTLLanguageVersion3_2;
      opts.mathMode = MTLMathModeSafe;
    }
    NSError* err = nil;
    NSString* src = [NSString stringWithUTF8String:source.c_str()];
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:opts error:&err];
    if (!lib) {
      INFO("Metal compile error: " << (err ? err.localizedDescription.UTF8String : "unknown"));
      INFO("Source:\n" << source);
    }
    REQUIRE(lib != nil);
  }
}

}  // namespace

TEST_CASE("Direct vector ALU emission omits redundant temps, identity swizzles, and unused locals",
          "[gpu][metal][msl_opt]") {
  // Pixel shader:
  //   add r1.xyzw, r0.xyzw, c0.xyzw
  //   dp4 r0.w, r1.xyzw, c1.xyzw
  //   alloc export=color
  //   max oC0.xyzw, r0.xyzw, r0.xyzw  (mov oC0, r0)
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(2, 2, 0, false), MakeAlloc(0));
  AppendCfPair(ucode, MakeExec(4, 1, 0, true), {0, 0});
  // ALU 0 (addr 2): add r1.xyzw, r0, c0
  AppendAlu(ucode, 0 /* kAdd */, 1, 0b1111, false,
            0, 0, true, 0, 0, false);
  // ALU 1 (addr 3): dp4 r0.w, r1, c1
  AppendAlu(ucode, 15 /* kDp4 */, 0, 0b1000, false,
            1, 0, true, 1, 0, false);
  // ALU 2 (addr 4): max oC0.xyzw, r0, r0 (export_data=1, dest=0 -> oC0)
  AppendAlu(ucode, 2 /* kMax */, 0, 0b1111, true,
            0, 0, true, 0, 0, true);

  MslTranslatorConfig cfg;
  cfg.gamma_render_target_as_unorm8 = false;
  auto res = TranslateUcode(xenos::ShaderType::kPixel, ucode, 0x1u, cfg);
  INFO("Reason: " << res.reason);
  REQUIRE(res.ok);

  // Direct vector add without temp or .xyzw swizzle.
  CHECK(Contains(res.source, "r1 = r0 + xe_float[0];"));
  CHECK_FALSE(Contains(res.source, ".xyzw"));
  CHECK_FALSE(Contains(res.source, "float4 v0 = float4(0.0f);"));

  // Compact dot product written directly to r0.w.
  CHECK(Contains(res.source, "r0.w = xe_dp4(r1, xe_float[1]);"));

  // Direct mov to color export.
  CHECK(Contains(res.source, "xe_oc0 = r0;"));

  // Unused helpers and local state variables must be omitted.
  CHECK_FALSE(Contains(res.source, "xe_f32_to_f16"));
  CHECK_FALSE(Contains(res.source, "xe_shared_load"));
  CHECK_FALSE(Contains(res.source, "xe_shared_store"));
  CHECK_FALSE(Contains(res.source, "xe_weights_frc"));
  CHECK_FALSE(Contains(res.source, "xe_tex_post"));
  CHECK_FALSE(Contains(res.source, "int a0 = 0;"));
  CHECK_FALSE(Contains(res.source, "int xe_aL = 0;"));
  CHECK_FALSE(Contains(res.source, "bool p0 = false;"));
  CHECK_FALSE(Contains(res.source, "float ps = 0.0f;"));
  CHECK_FALSE(Contains(res.source, "xe_grad_h_lod"));
  CHECK_FALSE(Contains(res.source, "xe_grad_v"));

  RequireCompilesOnMetal(res.source);
}

TEST_CASE("Co-issued vector+scalar ALU preserves register read-before-write hazards and omits float4(ps)",
          "[gpu][metal][msl_opt]") {
  // Two instructions:
  //   1) Hazard: vector writes r0.xy, co-issued scalar reads r0.z (adds r0.z, r0.w) -> MUST buffer vector in temp!
  //   2) Independent: vector writes r1.xy, co-issued scalar reads r0.x -> direct store allowed!
  //   3) Scalar writes r1.z from ps -> must NOT emit float4(ps).
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(2, 2, 0, false), MakeAlloc(0));
  AppendCfPair(ucode, MakeExec(4, 1, 0, true), {0, 0});
  // ALU 0: add r0.xy, r0, c0  +  adds r1.z, r0.xy (reads r0 -> hazard!)
  AppendAlu(ucode, 0 /* kAdd */, 0, 0b0011, false,
            0, 0, true, 0, 0, false,
            0 /* kAdds */, 1, 0b0100, 0, 0, true);
  // ALU 1: mul r1.xy, r0, c0  +  adds r0.w, r0.xy (vector writes r1, scalar reads r0 -> no hazard!)
  AppendAlu(ucode, 1 /* kMul */, 1, 0b0011, false,
            0, 0, true, 0, 0, false,
            0 /* kAdds */, 0, 0b1000, 0, 0, true);
  // ALU 2: mov oC0, r1
  AppendAlu(ucode, 2 /* kMax */, 0, 0b1111, true,
            1, 0, true, 1, 0, true);

  MslTranslatorConfig cfg;
  cfg.gamma_render_target_as_unorm8 = false;
  auto res = TranslateUcode(xenos::ShaderType::kPixel, ucode, 0x1u, cfg);
  INFO("Reason: " << res.reason);
  REQUIRE(res.ok);

  // Hazard case: vector result buffered into v0 before ps reads r0.
  CHECK(Contains(res.source, "v0.xy = r0.xy + xe_float[0].xy;"));
  CHECK(Contains(res.source, "r0.xy = v0.xy;"));
  // Independent case: direct store via xe_mul with no temp.
  CHECK(Contains(res.source, "r1.xy = xe_mul(r0.xy, xe_float[0].xy);"));
  // Scalar store uses ps directly without float4(ps).
  CHECK(Contains(res.source, "r1.z = ps;"));
  CHECK(Contains(res.source, "r0.w = ps;"));
  CHECK_FALSE(Contains(res.source, "float4(ps)"));

  RequireCompilesOnMetal(res.source);
}

TEST_CASE("Texture 2D fetch uses float2 coords/grads, xe_tex_post, branchless PWL gamma, and supports baked dwords",
          "[gpu][metal][msl_opt]") {
  // Pixel shader:
  //   tfetch2D r0.xyzw, r0.xy, tf0 (4-channel)
  //   tfetch2D r1.x___, r0.xy, tf1 (1-channel -> if/else without select)
  //   add oC0, r0, r1
  std::vector<uint32_t> ucode;
  // Sequence: 2 bits per instruction, 1 = fetch -> 0b0101 = 5
  AppendCfPair(ucode, MakeExec(2, 2, 0b0101u, false), MakeAlloc(0));
  AppendCfPair(ucode, MakeExec(4, 1, 0, true), {0, 0});
  // Fetch 0: r0.xyzw = tfetch2D(r0.xy, tf0); octal 03210
  AppendTexFetch2D(ucode, 0, 03210u, 0, 0, true);
  // Fetch 1: r1.x___ = tfetch2D(r0.xy, tf1); octal 07770
  AppendTexFetch2D(ucode, 1, 07770u, 0, 1, false);
  // ALU: add oC0, r0, r1
  AppendAlu(ucode, 0 /* kAdd */, 0, 0b1111, true,
            0, 0, true, 1, 0, true);

  MslTranslatorConfig cfg;
  cfg.gamma_render_target_as_unorm8 = true;

  // Test with baked constant dwords (fetch word 1 & 3 of tf0).
  std::vector<MslBakedDword> baked = {
      {MslBakedDword::kFetch, 1u, 6u, 0xFFFFFFFFu},
      {MslBakedDword::kFetch, 3u, 0u, 0xFFFFFFFFu},
  };
  auto res = TranslateUcode(xenos::ShaderType::kPixel, ucode, 0x1u, cfg, baked);
  INFO("Reason: " << res.reason);
  REQUIRE(res.ok);

  // Compact 2D float2 types & single-call post-process.
  CHECK(Contains(res.source, "float2 sz"));
  CHECK(Contains(res.source, "float2 tc"));
  CHECK(Contains(res.source, "float2 gh"));
  CHECK(Contains(res.source, "float2 gv"));
  CHECK(Contains(res.source, "xe_tex_post("));
  CHECK(Contains(res.source, "xe_pwl_to_linear4("));
  CHECK(Contains(res.source, "xe_linear_to_pwl3("));
  // Baked fetch words must be substituted and recorded in baked_used.
  CHECK(res.baked_used.size() == 2);
  CHECK(Contains(res.source, "xe_tex_post(t0, sg3, 6u, 0u)"));
  // Single-channel fetch uses clean if/else without select.
  CHECK(Contains(res.source, "else {\n      t"));

  RequireCompilesOnMetal(res.source);
}

TEST_CASE("Vertex fetch hoists xe_smem, uses xe_vload/xe_bswap, and skips temp unpack for float32",
          "[gpu][metal][msl_opt]") {
  // Vertex shader:
  //   vfetch r1.xyz1, r0.x, vf0 (k_32_32_32_FLOAT = 57, offset 0, stride 8)
  //   vfetch_mini r0.xy, offset 4 (k_32_32_FLOAT = 37)
  //   alloc position; mov oPos, r1; alloc interpolators; mov o0, r0
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(3, 2, 0b0101u, false), MakeAlloc(1));
  AppendCfPair(ucode, MakeExec(5, 1, 0, false), MakeAlloc(2));
  AppendCfPair(ucode, MakeExec(6, 1, 0, true), {0, 0});
  AppendVertexFetch(ucode, 1, 0, 0, 0, 57 /* k_32_32_32_FLOAT */, 0, 8, 05210u, false);
  AppendVertexFetch(ucode, 0, 0, 0, 0, 37 /* k_32_32_FLOAT */, 4, 8, 07710u, true);
  AppendAlu(ucode, 2 /* kMax */, 62 /* oPos */, 0b1111, true, 1, 0, true, 1, 0, true);
  AppendAlu(ucode, 2 /* kMax */, 0 /* o0 */, 0b1111, true, 0, 0, true, 0, 0, true);

  auto res = TranslateUcode(xenos::ShaderType::kVertex, ucode, 0x1u);
  INFO("Reason: " << res.reason);
  REQUIRE(res.ok);

  // Hoisted shared-memory buffer selector, xe_vload, xe_bswap, and direct float32 store.
  CHECK(Contains(res.source, "constant XeBuf* xe_smem ="));
  CHECK(Contains(res.source, "xe_vload(xe_smem,"));
  CHECK(Contains(res.source, "xe_bswap("));
  CHECK(Contains(res.source, "as_type<float4>(vw0)"));
  CHECK_FALSE(Contains(res.source, "float4 vr"));
  CHECK_FALSE(Contains(res.source, "float4 xe_pse"));

  RequireCompilesOnMetal(res.source);
}

TEST_CASE("Apple Silicon GPU bit-exact differential verification of Wave 7 MSL helpers vs scalar reference",
          "[gpu][metal][msl_opt]") {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      SKIP("No Metal device available");
    }

    // Kernel compares every Wave 7 helper bit-for-bit (as_type<uint>) against
    // the exact pre-Wave-7 scalar implementation on the real GPU.
    static const char* kKernelSrc = R"MSL(
#pragma METAL fp math_mode(safe)
#pragma METAL fp contract(off)
#include <metal_stdlib>
using namespace metal;

template <typename T> static inline T xe_mul(T a, T b) {
  return select(a * b, T(0.0f), fast::min(abs(a), abs(b)) == 0.0f);
}
static inline float xe_dp4(float4 a, float4 b) { float4 p = xe_mul(a, b); return ((p.x + p.y) + p.z) + p.w; }
static inline float xe_dp4_sq(float4 a) { float4 p = a * a; return ((p.x + p.y) + p.z) + p.w; }
static inline float xe_dp3(float3 a, float3 b) { float3 p = xe_mul(a, b); return (p.x + p.y) + p.z; }
static inline float xe_dp3_sq(float3 a) { float3 p = a * a; return (p.x + p.y) + p.z; }
static inline float xe_dp2add(float2 a, float2 b, float c) { float2 p = xe_mul(a, b); return (p.x + p.y) + c; }
static inline float xe_dp2add_sq(float2 a, float c) { float2 p = a * a; return (p.x + p.y) + c; }

template <typename T> static inline T xe_bswap(T v, uint e) {
  if (e == 1u || e == 2u) { v = ((v & 0x00FF00FFu) * 256u) + ((v >> 8u) & 0x00FF00FFu); }
  if (e == 2u || e == 3u) { v = (v >> 16u) | (v << 16u); }
  return v;
}

static inline float4 xe_pwl_to_linear4(float4 v) {
  bool4 hi = v >= (0.376470596f);
  bool4 gt = v >= select(float4(0.250980407f), float4(0.752941191f), hi);
  float4 s = select(select(float4(0.0009765625f), float4(0.001953125f), gt), select(float4(0.00390625f), float4(0.0078125f), gt), hi);
  float4 o = select(select(float4(0.0f), float4(-64.0f), gt), select(float4(-256.0f), float4(-1024.0f), gt), hi);
  v = fast::saturate(v) * (261120.0f);
  v = fma(v, s, o);
  v = v + fast::trunc(v * s);
  return v * (0.000977517106f);
}

static inline float3 xe_linear_to_pwl3(float3 v) {
  bool3 hi = v >= (0.12512219f);
  bool3 gt = v >= select(float3(0.0625610948f), float3(0.500488758f), hi);
  float3 s = select(select(float3(1023.0f), float3(511.5f), gt), select(float3(255.75f), float3(127.875f), gt), hi);
  float3 o = select(select(float3(0.0f), float3(0.125490203f), gt), select(float3(0.250980407f), float3(0.501960814f), gt), hi);
  return fma(fast::trunc(v * s), (0.00392156886f), o);
}

static inline float4 xe_tex_post(float4 v, uint4 sg, uint f1, uint f3) {
  if (any(sg >= 2u)) {
    v = select(v, fma(v, 2.0f, -1.0f), sg == 2u);
    if (any(sg == 3u)) { v = select(v, xe_pwl_to_linear4(v), sg == 3u); }
  }
  uint fmt = f1 & 63u;
  if ((f3 & 1u) != 0u) {
    uint m = fmt & 31u;
    float sc = (fmt < 32u) ? (((0x07000000u >> m) & 1u) ? 65535.0f : (((0x4744u >> m) & 1u) ? 255.0f : 1.0f)) : 1.0f;
    v = select(v, v * sc, sg == 0u);
  } else if ((((fmt < 32u) ? 0x0723E7FCu : 0x5DC60000u) >> (fmt & 31u)) & 1u) {
    float4 q = rint(v * 65536.0f) * (1.0f / 65536.0f);
    v = select(v, q, sg == 0u);
  }
  float ea = as_type<float>((uint(extract_bits(as_type<int>(f3), 13, 6)) << 23u) + 0x3F800000u);
  return v * ea;
}

// Reference pre-Wave-7 scalar implementations.
static inline float ref_pwl_to_linear(float v) {
  float s, o;
  if (v >= (0.376470596f)) {
    bool t = v >= (0.752941191f);
    s = t ? (0.0078125f) : (0.00390625f);
    o = t ? (-1024.0f) : (-256.0f);
  } else {
    bool t = v >= (0.250980407f);
    s = t ? (0.001953125f) : (0.0009765625f);
    o = t ? (-64.0f) : (0.0f);
  }
  v = fast::saturate(v);
  v = v * (261120.0f);
  v = fma(v, s, o);
  s = fast::trunc(v * s);
  v = v + s;
  v = v * (0.000977517106f);
  return v;
}

static inline float ref_linear_to_pwl(float v) {
  float s, o;
  if (v >= (0.12512219f)) {
    bool t = v >= (0.500488758f);
    s = t ? (127.875f) : (255.75f);
    o = t ? (0.501960814f) : (0.250980407f);
  } else {
    bool t = v >= (0.0625610948f);
    s = t ? (511.5f) : (1023.0f);
    o = t ? (0.125490203f) : (0.0f);
  }
  v = fast::trunc(v * s);
  v = fma(v, (0.00392156886f), o);
  return v;
}

static inline float4 ref_tex_post(float4 v, uint4 sg, uint f1, uint f3) {
  for (uint i = 0; i < 4; ++i) {
    if (sg[i] == 2u) v[i] = fma(v[i], 2.0f, -1.0f);
    else if (sg[i] == 3u) v[i] = ref_pwl_to_linear(v[i]);
  }
  if ((f3 & 1u) != 0u) {
    uint fmt = f1 & 63u;
    float sc = (fmt == 24u || fmt == 25u || fmt == 26u) ? 65535.0f :
               ((fmt == 2u || fmt == 6u || fmt == 8u || fmt == 9u || fmt == 10u || fmt == 14u) ? 255.0f : 1.0f);
    for (uint i = 0; i < 4; ++i) if (sg[i] == 0u) v[i] *= sc;
  } else {
    uint qf = f1 & 63u;
    if ((((qf < 32u) ? 0x0723E7FCu : 0x5DC60000u) >> (qf & 31u)) & 1u) {
      for (uint i = 0; i < 4; ++i) if (sg[i] == 0u) v[i] = rint(v[i] * 65536.0f) * (1.0f / 65536.0f);
    }
  }
  float ea = as_type<float>(extract_bits(as_type<int>(f3), 13, 6) * 8388608 + as_type<int>(1.0f));
  return v * ea;
}

static inline bool bits_eq(float a, float b) {
  if (isnan(a) && isnan(b)) return true;
  return as_type<uint>(a) == as_type<uint>(b);
}

kernel void verify_wave7(device atomic_uint* mismatches [[buffer(0)]],
                         uint tid [[thread_position_in_grid]]) {
  if (tid > 0) return;
  uint bad = 0;

  // 1. Edge-case xe_mul & dot products (including +-0, denormal, +-Inf, NaN).
  const float edges[10] = {
    0.0f, -0.0f, 1.0f, -1.0f,
    as_type<float>(0x00000001u),  // smallest subnormal
    as_type<float>(0x7F800000u),  // +Inf
    as_type<float>(0xFF800000u),  // -Inf
    as_type<float>(0x7FC00000u),  // NaN
    -3.5f, 42.25f
  };
  for (uint i = 0; i < 10; ++i) {
    for (uint j = 0; j < 10; ++j) {
      float a = edges[i], b = edges[j];
      float opt = xe_mul(a, b);
      float ref = a * b;
      ref = (fast::min(abs(a), abs(b)) == 0.0f) ? 0.0f : ref;
      if (!bits_eq(opt, ref)) bad++;
    }
    // Identical operand check: a*a == xe_mul(a, a)
    float a = edges[i];
    if (!bits_eq(a * a, xe_mul(a, a))) bad++;
  }

  // 2. Dot products (dp4, dp3, dp2add + _sq variants).
  float4 da = float4(0.0f, -3.5f, 1.25f, as_type<float>(0x7F800000u));
  float4 db = float4(as_type<float>(0x7F800000u), 2.0f, -0.5f, 0.0f);
  float opt4 = xe_dp4(da, db);
  float p0 = (fast::min(abs(da.x), abs(db.x)) == 0.0f) ? 0.0f : (da.x * db.x);
  float p1 = (fast::min(abs(da.y), abs(db.y)) == 0.0f) ? 0.0f : (da.y * db.y);
  float p2 = (fast::min(abs(da.z), abs(db.z)) == 0.0f) ? 0.0f : (da.z * db.z);
  float p3 = (fast::min(abs(da.w), abs(db.w)) == 0.0f) ? 0.0f : (da.w * db.w);
  float ref4 = ((p0 + p1) + p2) + p3;
  if (!bits_eq(opt4, ref4)) bad++;
  if (!bits_eq(xe_dp3(da.xyz, db.xyz), (p0 + p1) + p2)) bad++;
  if (!bits_eq(xe_dp2add(da.xy, db.xy, 7.5f), (p0 + p1) + 7.5f)) bad++;
  float4 sq = float4(-0.0f, 1.5f, -2.25f, 0.5f);
  if (!bits_eq(xe_dp4_sq(sq), xe_dp4(sq, sq))) bad++;
  if (!bits_eq(xe_dp3_sq(sq.xyz), xe_dp3(sq.xyz, sq.xyz))) bad++;
  if (!bits_eq(xe_dp2add_sq(sq.xy, 3.0f), xe_dp2add(sq.xy, sq.xy, 3.0f))) bad++;

  // 3. PWL gamma to linear & linear to PWL across breakpoints and sweep.
  for (uint k = 0; k < 256; ++k) {
    float x = (float(k) - 10.0f) / 235.0f;
    float4 v4 = float4(x, x + 0.001f, x + 0.25f, x + 0.5f);
    float4 o4 = xe_pwl_to_linear4(v4);
    for (uint c = 0; c < 4; ++c) {
      if (!bits_eq(o4[c], ref_pwl_to_linear(v4[c]))) bad++;
    }
    float3 v3 = fast::saturate(v4.xyz);
    float3 l3 = xe_linear_to_pwl3(v3);
    for (uint c = 0; c < 3; ++c) {
      if (!bits_eq(l3[c], ref_linear_to_pwl(v3[c]))) bad++;
    }
  }

  // 4. xe_tex_post across all 64 formats, both num_formats, all 4 sign modes,
  //    and exp_adjust boundaries (-32, -1, 0, +1, +31).
  const int exps[5] = {-32, -1, 0, 1, 31};
  float4 sample_val = float4(0.12345678f, 0.45678901f, 0.78901234f, 0.99902344f);
  for (uint fmt = 0; fmt < 64; ++fmt) {
    for (uint nf = 0; nf < 2; ++nf) {
      for (uint ei = 0; ei < 5; ++ei) {
        uint f3 = nf | ((uint(exps[ei]) & 0x3Fu) << 13u);
        uint4 sg = uint4(fmt & 3u, (fmt + 1u) & 3u, (fmt + 2u) & 3u, (fmt + 3u) & 3u);
        float4 opt = xe_tex_post(sample_val, sg, fmt, f3);
        float4 ref = ref_tex_post(sample_val, sg, fmt, f3);
        for (uint c = 0; c < 4; ++c) {
          if (!bits_eq(opt[c], ref[c])) bad++;
        }
      }
    }
  }

  // 5. xe_bswap across all 4 endian modes.
  uint w = 0x12345678u;
  if (xe_bswap(w, 0u) != 0x12345678u) bad++;
  if (xe_bswap(w, 1u) != 0x34127856u) bad++;
  if (xe_bswap(w, 2u) != 0x78563412u) bad++;
  if (xe_bswap(w, 3u) != 0x56781234u) bad++;

  atomic_store_explicit(mismatches, bad, memory_order_relaxed);
}
)MSL";

    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) {
      opts.languageVersion = MTLLanguageVersion3_2;
      opts.mathMode = MTLMathModeSafe;
    }
    NSError* err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(kKernelSrc) options:opts error:&err];
    if (!lib) {
      INFO("Kernel compile error: " << (err ? err.localizedDescription.UTF8String : "unknown"));
    }
    REQUIRE(lib != nil);
    id<MTLFunction> fn = [lib newFunctionWithName:@"verify_wave7"];
    REQUIRE(fn != nil);
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:fn error:&err];
    REQUIRE(pso != nil);

    id<MTLBuffer> buf = [device newBufferWithLength:sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];
    *static_cast<uint32_t*>(buf.contents) = 0xDEADBEEFu;

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    REQUIRE(cb.status == MTLCommandBufferStatusCompleted);

    const uint32_t mismatches = *static_cast<const uint32_t*>(buf.contents);
    CHECK(mismatches == 0u);
  }
}

TEST_CASE("A point-sampled 8-bit unsigned channel comes back at 16 fractional bits on the GPU",
          "[gpu][metal][msl_opt]") {
  // Xenos returns fixed-format texels rounded to 16 fractional bits, so 128 reads as
  // round(128 / 255 * 65536) / 65536 = 0x3F008100. Shaders that split 8-bit stencil
  // classes compare against exactly that value with >=; an exact 128 / 255 (0x3F008081)
  // falls below it and lands in the wrong class.
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(1, 2, 0b01u, true), MakeAlloc(0));  // instructions follow this one pair
  AppendTexFetch2D(ucode, 0, 03210u, 0, 0, true);
  AppendAlu(ucode, 0 /* kAdd */, 0, 0b1111, true, 0, 0, true, 0, 0, true);
  auto res = TranslateUcode(xenos::ShaderType::kPixel, ucode, 0x1u);
  INFO("Reason: " << res.reason);
  REQUIRE(res.ok);
  // The translator's own helpers, up to the end of xe_tex_post.
  const size_t post = res.source.find("static inline float4 xe_tex_post(");
  REQUIRE(post != std::string::npos);
  const size_t post_end = res.source.find("\n}\n", post);
  REQUIRE(post_end != std::string::npos);
  std::string source = res.source.substr(0, post_end + 3);
  source += R"MSL(
kernel void sample_q16(texture2d<float> t [[texture(0)]], device uint* out [[buffer(0)]],
                       uint i [[thread_position_in_grid]]) {
  constexpr sampler s(filter::nearest, coord::normalized);
  float4 v = t.sample(s, float2((float(i) + 0.5f) / 256.0f, 0.5f), level(0.0f));
  // k_8_8_8_8 (format 6), normalized num_format, unsigned.
  out[i] = as_type<uint>(xe_tex_post(v, uint4(0u), 6u, 0u).x);
}
)MSL";

  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      SKIP("no Metal device");
    }
    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) {
      opts.languageVersion = MTLLanguageVersion3_2;
      opts.mathMode = MTLMathModeSafe;
    }
    NSError* err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(source.c_str()) options:opts error:&err];
    INFO("Kernel compile error: " << (err ? err.localizedDescription.UTF8String : "none"));
    REQUIRE(lib != nil);
    id<MTLComputePipelineState> pso =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sample_q16"]
                                              error:&err];
    REQUIRE(pso != nil);

    MTLTextureDescriptor* desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:256
                                                          height:1
                                                       mipmapped:NO];
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
    std::vector<uint32_t> texels(256);
    for (uint32_t i = 0; i < 256; ++i) texels[i] = i;
    [tex replaceRegion:MTLRegionMake2D(0, 0, 256, 1)
           mipmapLevel:0
             withBytes:texels.data()
           bytesPerRow:256 * sizeof(uint32_t)];
    id<MTLBuffer> buf = [device newBufferWithLength:256 * sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setTexture:tex atIndex:0];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    REQUIRE(cb.status == MTLCommandBufferStatusCompleted);

    const auto* out = static_cast<const uint32_t*>(buf.contents);
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < 256; ++i) {
      const float expected = float(std::lround(i * 65536.0 / 255.0)) / 65536.0f;
      if (out[i] != std::bit_cast<uint32_t>(expected)) {
        UNSCOPED_INFO("texel " << i << " read 0x" << std::hex << out[i]);
        ++mismatches;
      }
    }
    CHECK(mismatches == 0u);
    const float threshold = std::bit_cast<float>(0x3F008100u);
    CHECK(std::bit_cast<float>(out[128]) >= threshold);
    CHECK(std::bit_cast<float>(out[127]) < threshold);
  }
}
