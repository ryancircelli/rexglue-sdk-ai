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
  // (The signs variable is hoisted, so its number is not fixed.)
  CHECK(Contains(res.source, "t0 = xe_tex_post(t0, sg"));
  CHECK(Contains(res.source, ", 6u, 0u);"));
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

// ---------------------------------------------------------------------------
// Wave 8: constant-only fetch setup hoisted and shared, argument buffer and
// helpers declared on demand, merged per-lane vertex unpack, folded
// alpha-to-mask sample bits.
// ---------------------------------------------------------------------------

namespace {

size_t Count(const std::string& haystack, const std::string& needle) {
  size_t n = 0;
  for (size_t pos = haystack.find(needle); pos != std::string::npos;
       pos = haystack.find(needle, pos + 1)) {
    ++n;
  }
  return n;
}

// Slot of each XeTop member: every member and every uint64_t array element is
// one 8-byte slot.
std::vector<std::pair<std::string, uint32_t>> TopSlots(const std::string& source) {
  std::vector<std::pair<std::string, uint32_t>> slots;
  const size_t begin = source.find("struct XeTop {");
  if (begin == std::string::npos) {
    return slots;
  }
  const size_t end = source.find("};", begin);
  std::string body = source.substr(begin + 14, end - begin - 14);
  uint32_t slot = 0;
  for (size_t pos = 0; pos < body.size();) {
    size_t semi = body.find(';', pos);
    if (semi == std::string::npos) break;
    std::string decl = body.substr(pos, semi - pos);
    pos = semi + 1;
    size_t bracket = decl.find('[');
    if (bracket != std::string::npos) {
      slot += uint32_t(std::stoul(decl.substr(bracket + 1)));
      continue;
    }
    size_t name = decl.find_last_of(" *");
    slots.emplace_back(decl.substr(name + 1), slot++);
  }
  return slots;
}

uint32_t SlotOf(const std::vector<std::pair<std::string, uint32_t>>& slots,
                const std::string& name) {
  for (const auto& [n, s] : slots) {
    if (n == name) return s;
  }
  return UINT32_MAX;
}

std::vector<uint32_t> TwoFetchesSameConstant() {
  // tfetch2D r0, r0.xy, tf0; tfetch2D r1, r1.xy, tf0; add oC0, r0, r1
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(2, 2, 0b0101u, false), MakeAlloc(0));
  AppendCfPair(ucode, MakeExec(4, 1, 0, true), {0, 0});
  AppendTexFetch2D(ucode, 0, 03210u, 0, 0, true);
  AppendTexFetch2D(ucode, 1, 03210u, 1, 0, true);
  AppendAlu(ucode, 0 /* kAdd */, 0, 0b1111, true, 0, 0, true, 1, 0, true);
  return ucode;
}

}  // namespace

TEST_CASE("Wave 8: fetch-constant setup is declared once at function scope and shared",
          "[gpu][metal][msl_opt][msl_wave8]") {
  auto res = TranslateUcode(xenos::ShaderType::kPixel, TwoFetchesSameConstant(), 0x3u);
  INFO("Reason: " << res.reason);
  REQUIRE(res.ok);
  INFO(res.source);
  // Two fetches of tf0: one size, signs, sign mask, LOD and sampler.
  CHECK(Count(res.source, "float2 sz") == 1);
  CHECK(Count(res.source, "  uint4 sg") == 1);  // (not the helper's parameter)
  CHECK(Count(res.source, "bool4 isg") == 1);
  CHECK(Count(res.source, "float lod") == 1);
  CHECK(Count(res.source, "sampler smp") == 1);
  CHECK(Count(res.source, " = xe_tl.smp[xe_desc[") == 1);
  // ...declared before the guest program, the per-fetch coordinates inside it.
  const size_t program = res.source.find("  do {");
  REQUIRE(program != std::string::npos);
  CHECK(res.source.find("float2 sz") < program);
  CHECK(res.source.find("sampler smp") < program);
  CHECK(res.source.find("float2 tc") > program);
  CHECK(Count(res.source, "xe_tex_post(t") == 2);  // one call per fetch
  RequireCompilesOnMetal(res.source);
}

TEST_CASE("Wave 8: the argument buffer declares only used members, at their slots",
          "[gpu][metal][msl_opt][msl_wave8]") {
  // ALU only: no texture or sampler descriptors at all.
  std::vector<uint32_t> alu;
  AppendCfPair(alu, MakeExec(2, 1, 0, false), MakeAlloc(0));
  AppendCfPair(alu, MakeExec(3, 1, 0, true), {0, 0});
  AppendAlu(alu, 0 /* kAdd */, 1, 0b1111, false, 0, 0, true, 0, 0, false);
  AppendAlu(alu, 2 /* kMax */, 0, 0b1111, true, 1, 0, true, 1, 0, true);
  auto plain = TranslateUcode(xenos::ShaderType::kPixel, alu, 0x1u);
  REQUIRE(plain.ok);
  INFO(plain.source);
  CHECK_FALSE(Contains(plain.source, "texture2d_array"));
  CHECK_FALSE(Contains(plain.source, "texture3d"));
  CHECK_FALSE(Contains(plain.source, "texturecube"));
  CHECK_FALSE(Contains(plain.source, "struct XeSmp"));
  CHECK_FALSE(Contains(plain.source, "(void)xe_"));
  CHECK_FALSE(Contains(plain.source, "xe_bool_loop"));
  auto plain_slots = TopSlots(plain.source);
  CHECK(SlotOf(plain_slots, "sys") == 10);
  CHECK(SlotOf(plain_slots, "ps_float") == 21);
  CHECK(SlotOf(plain_slots, "t2d") == UINT32_MAX);
  RequireCompilesOnMetal(plain.source);

  // 2D fetches: the 2D-array view and samplers, no 3D or cube view.
  auto tex = TranslateUcode(xenos::ShaderType::kPixel, TwoFetchesSameConstant(), 0x3u);
  REQUIRE(tex.ok);
  CHECK(Contains(tex.source, "struct XeTex2DA"));
  CHECK_FALSE(Contains(tex.source, "struct XeTex3D"));
  CHECK_FALSE(Contains(tex.source, "struct XeTexCube"));
  auto slots = TopSlots(tex.source);
  CHECK(SlotOf(slots, "t2d") == 1);
  CHECK(SlotOf(slots, "smp") == 9);
  CHECK(SlotOf(slots, "sys") == 10);
  CHECK(SlotOf(slots, "ps_fetch") == 22);
  CHECK(SlotOf(slots, "ps_desc") == 23);

  // On the GPU: the slimmed declaration reads every member from the slot the
  // command processor fills (32 slots of 8 bytes).
  const size_t decl_begin = tex.source.find("struct XeTex2DA");
  const size_t decl_end = tex.source.find("};", tex.source.find("struct XeTop {")) + 3;
  std::string source = "#include <metal_stdlib>\nusing namespace metal;\n" +
                       tex.source.substr(decl_begin, decl_end - decl_begin);
  source += R"MSL(
kernel void read_top(constant XeTop& xe_tl [[buffer(0)]], device uint* out [[buffer(1)]]) {
  out[0] = xe_tl.sys[3];
  out[1] = xe_tl.ps_fetch[1];
  out[2] = xe_tl.ps_desc[0];
  out[3] = uint(xe_tl.t2d[0].va);
  out[4] = uint(xe_tl.smp[0].a);
}
)MSL";
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      SKIP("no Metal device");
    }
    NSError* err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(source.c_str()) options:nil error:&err];
    INFO("Compile error: " << (err ? err.localizedDescription.UTF8String : "none") << "\n" << source);
    REQUIRE(lib != nil);
    id<MTLComputePipelineState> pso = [device
        newComputePipelineStateWithFunction:[lib newFunctionWithName:@"read_top"]
                                      error:&err];
    REQUIRE(pso != nil);
    // Each slot points at a 64-byte buffer whose words are 0x<slot>00 + index.
    std::vector<id<MTLBuffer>> pointees;
    std::vector<uint64_t> top(32);
    for (uint32_t slot = 0; slot < 32; ++slot) {
      uint32_t words[16];
      for (uint32_t i = 0; i < 16; ++i) words[i] = (slot << 8) | i;
      id<MTLBuffer> b = [device newBufferWithBytes:words length:sizeof(words)
                                           options:MTLResourceStorageModeShared];
      pointees.push_back(b);
      top[slot] = b.gpuAddress;
    }
    id<MTLBuffer> top_buf = [device newBufferWithBytes:top.data()
                                                length:top.size() * sizeof(uint64_t)
                                               options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [device newBufferWithLength:5 * sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:top_buf offset:0 atIndex:0];
    [enc setBuffer:out offset:0 atIndex:1];
    for (id<MTLBuffer> b : pointees) {
      [enc useResource:b usage:MTLResourceUsageRead];
    }
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    const auto* o = static_cast<const uint32_t*>(out.contents);
    CHECK(o[0] == ((10u << 8) | 3u));   // sys[3]
    CHECK(o[1] == ((22u << 8) | 1u));   // ps_fetch[1]
    CHECK(o[2] == ((23u << 8) | 0u));   // ps_desc[0]
    CHECK(o[3] == ((1u << 8) | 0u));    // t2d[0].va (low word)
    CHECK(o[4] == ((9u << 8) | 2u));    // smp[0].a: after the 8-byte sampler
  }
}

TEST_CASE("Wave 8: only the dot-product helpers the shader calls are defined",
          "[gpu][metal][msl_opt][msl_wave8]") {
  // add r1, r0, c0; dp4 r0.w, r1, c1; mov oC0, r0
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(2, 2, 0, false), MakeAlloc(0));
  AppendCfPair(ucode, MakeExec(4, 1, 0, true), {0, 0});
  AppendAlu(ucode, 0 /* kAdd */, 1, 0b1111, false, 0, 0, true, 0, 0, false);
  AppendAlu(ucode, 15 /* kDp4 */, 0, 0b1000, false, 1, 0, true, 1, 0, false);
  AppendAlu(ucode, 2 /* kMax */, 0, 0b1111, true, 0, 0, true, 0, 0, true);
  auto res = TranslateUcode(xenos::ShaderType::kPixel, ucode, 0x1u);
  REQUIRE(res.ok);
  CHECK(Contains(res.source, "static inline float xe_dp4(float4 a, float4 b)"));
  CHECK(Contains(res.source, "xe_mul("));
  CHECK_FALSE(Contains(res.source, "xe_dp4_sq"));
  CHECK_FALSE(Contains(res.source, "xe_dp3"));
  CHECK_FALSE(Contains(res.source, "xe_dp2add"));
  // Alpha to coverage: one select per sample bit, no all-ones temporaries.
  CHECK(Contains(res.source, "xe_a2m_cov = (xe_oc0.w >= fma(xe_a2m_o, (-0.0625f), 0.75f)) ? 1u : 0u;"));
  CHECK(Contains(res.source, "xe_a2m_cov |= (xe_oc0.w >= fma(xe_a2m_o, (-0.0625f), 0.25f)) ? 2u : 0u;"));
  CHECK_FALSE(Contains(res.source, "uint a2m"));
  RequireCompilesOnMetal(res.source);
}

TEST_CASE("Wave 8: vertex fetch shares the buffer end and scales all lanes in one line",
          "[gpu][metal][msl_opt][msl_wave8]") {
  // vfetch r1, r0.x, vf0 (k_8_8_8_8 normalized, offset 0); vfetch_mini r2 (offset 1);
  // mov oPos, r1; mov o0, r2
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(3, 2, 0b0101u, false), MakeAlloc(1));
  AppendCfPair(ucode, MakeExec(5, 1, 0, false), MakeAlloc(2));
  AppendCfPair(ucode, MakeExec(6, 1, 0, true), {0, 0});
  AppendVertexFetch(ucode, 1, 0, 0, 0, 6 /* k_8_8_8_8 */, 0, 2, 03210u, false);
  AppendVertexFetch(ucode, 2, 0, 0, 0, 6 /* k_8_8_8_8 */, 1, 2, 03210u, true);
  AppendAlu(ucode, 2 /* kMax */, 62 /* oPos */, 0b1111, true, 1, 0, true, 1, 0, true);
  AppendAlu(ucode, 2 /* kMax */, 0 /* o0 */, 0b1111, true, 2, 0, true, 2, 0, true);
  auto res = TranslateUcode(xenos::ShaderType::kVertex, ucode, 0x1u);
  INFO("Reason: " << res.reason);
  REQUIRE(res.ok);
  INFO(res.source);
  CHECK(Count(res.source, "uint vend") == 1);
  CHECK(Count(res.source, " * 0.00392156886f;") == 2);  // one line per fetch
  CHECK_FALSE(Contains(res.source, ".x * 0.00392156886f"));
  CHECK_FALSE(Contains(res.source, "texture2d_array"));
  RequireCompilesOnMetal(res.source);
}

TEST_CASE("Wave 8: merged vector forms match the per-lane forms bit for bit on the GPU",
          "[gpu][metal][msl_opt][msl_wave8]") {
  // Each pair: the pre-Wave-8 per-component emission and the Wave 8 one.
  static const char* kKernelSrc = R"MSL(
#pragma METAL fp math_mode(safe)
#pragma METAL fp contract(off)
#include <metal_stdlib>
using namespace metal;
static inline bool same(float a, float b) {
  return as_type<uint>(a) == as_type<uint>(b) || (isnan(a) && isnan(b));
}
static inline uint diff4(float4 a, float4 b) {
  return uint(!same(a.x, b.x)) + uint(!same(a.y, b.y)) + uint(!same(a.z, b.z)) + uint(!same(a.w, b.w));
}
kernel void verify_wave8(device const float4* in [[buffer(0)]], device atomic_uint* bad [[buffer(1)]],
                         uint i [[thread_position_in_grid]]) {
  float4 v = in[i];
  uint n = 0u;
  // Unsigned normalized scale (k_8_8_8_8).
  float4 r = v;
  r.x = r.x * 0.00392156886f; r.y = r.y * 0.00392156886f;
  r.z = r.z * 0.00392156886f; r.w = r.w * 0.00392156886f;
  float4 m = v;
  m = m * 0.00392156886f;
  n += diff4(r, m);
  // Signed clamp-to-minus-one (k_2_10_10_10): scale xyz, clamp xyzw.
  r = v;
  r.x = r.x * 0.00195694715f; r.y = r.y * 0.00195694715f; r.z = r.z * 0.00195694715f;
  r.x = fast::max(r.x, -1.0f); r.y = fast::max(r.y, -1.0f);
  r.z = fast::max(r.z, -1.0f); r.w = fast::max(r.w, -1.0f);
  m = v;
  m.xyz = m.xyz * 0.00195694715f;
  m = fast::max(m, float4(-1.0f));
  n += diff4(r, m);
  // Signed full range (fma with per-width constants, 10 and 2 bits).
  r = v;
  r.x = fma(r.x, 0.00195503421f, 0.000977517106f); r.y = fma(r.y, 0.00195503421f, 0.000977517106f);
  r.z = fma(r.z, 0.00195503421f, 0.000977517106f); r.w = fma(r.w, 0.666666687f, 0.333333343f);
  m = v;
  m.xyz = fma(m.xyz, float3(0.00195503421f), float3(0.000977517106f));
  m.w = fma(m.w, 0.666666687f, 0.333333343f);
  n += diff4(r, m);
  // Alpha to coverage bits.
  uint a0 = (v.w >= fma(v.x, (-0.0625f), 0.75f)) ? 0xFFFFFFFFu : 0u;
  uint cov_ref = a0 & 1u;
  uint a1 = (v.w >= fma(v.y, (-0.0625f), 0.25f)) ? 0xFFFFFFFFu : 0u;
  cov_ref = cov_ref | (a1 & 2u);
  uint cov = (v.w >= fma(v.x, (-0.0625f), 0.75f)) ? 1u : 0u;
  cov |= (v.w >= fma(v.y, (-0.0625f), 0.25f)) ? 2u : 0u;
  n += uint(cov != cov_ref);
  if (n != 0u) {
    atomic_fetch_add_explicit(bad, n, memory_order_relaxed);
  }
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
    id<MTLLibrary> lib = [device newLibraryWithSource:@(kKernelSrc) options:opts error:&err];
    INFO("Kernel compile error: " << (err ? err.localizedDescription.UTF8String : "none"));
    REQUIRE(lib != nil);
    id<MTLComputePipelineState> pso = [device
        newComputePipelineStateWithFunction:[lib newFunctionWithName:@"verify_wave8"]
                                      error:&err];
    REQUIRE(pso != nil);
    // Special values (zeros, denormals, extremes, infinities, NaN, integers as the
    // vertex unpack produces them) and a deterministic spread of bit patterns.
    const uint32_t specials[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu,
                                 0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
                                 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x437F0000u,
                                 0x43FF8000u, 0xC4000000u, 0x3F000000u, 0x40000000u};
    constexpr uint32_t kCount = 1u << 16;
    std::vector<uint32_t> bits(kCount * 4);
    uint32_t x = 0x12345678u;
    for (uint32_t i = 0; i < kCount * 4; ++i) {
      x ^= x << 13; x ^= x >> 17; x ^= x << 5;
      bits[i] = (i % 3 == 0) ? specials[x & 15u] : (i % 3 == 1 ? std::bit_cast<uint32_t>(float(x & 1023u) - 512.0f) : x);
    }
    id<MTLBuffer> in = [device newBufferWithBytes:bits.data() length:bits.size() * 4
                                          options:MTLResourceStorageModeShared];
    id<MTLBuffer> bad = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
    *static_cast<uint32_t*>(bad.contents) = 0;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:in offset:0 atIndex:0];
    [enc setBuffer:bad offset:0 atIndex:1];
    [enc dispatchThreads:MTLSizeMake(kCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    CHECK(*static_cast<const uint32_t*>(bad.contents) == 0u);
  }
}

// ---------------------------------------------------------------------------
// Wave 9: translated MSL is compiled at Metal 3.0 (metal_pipeline_cache.cc,
// kNativeMslLanguageVersion), which compiles faster than 3.2 and gives the same
// AIR. These pin that the translator's output keeps compiling there and gives
// the same bits on the GPU as at 3.2.
// ---------------------------------------------------------------------------

namespace {

// The runtime's options for translated MSL: Metal 3.0 (or 3.2), safe math.
id<MTLLibrary> CompileAt(id<MTLDevice> device, const std::string& source, bool metal30,
                         bool vertex = false) {
  MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
  if (@available(macOS 15.0, *)) {
    opts.languageVersion = metal30 ? MTLLanguageVersion3_0 : MTLLanguageVersion3_2;
    opts.mathMode = MTLMathModeSafe;
  }
  opts.preserveInvariance = vertex;
  NSError* err = nil;
  id<MTLLibrary> lib = [device newLibraryWithSource:@(source.c_str()) options:opts error:&err];
  if (!lib) {
    UNSCOPED_INFO("Metal compile error: " << (err ? err.localizedDescription.UTF8String : "unknown"));
  }
  return lib;
}

}  // namespace

TEST_CASE("Wave 9: translated shaders compile at Metal 3.0",
          "[gpu][metal][msl_opt][msl_wave9]") {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      SKIP("no Metal device");
    }
    std::vector<uint32_t> fetch;
    AppendCfPair(fetch, MakeExec(1, 2, 0b01u, true), MakeAlloc(0));
    AppendTexFetch2D(fetch, 0, 03210u, 0, 0, true);
    AppendAlu(fetch, 0 /* kAdd */, 0, 0b1111, true, 0, 0, true, 0, 0, true);
    std::vector<uint32_t> vfetch;
    AppendCfPair(vfetch, MakeExec(3, 2, 0b0101u, false), MakeAlloc(1));
    AppendCfPair(vfetch, MakeExec(5, 1, 0, false), MakeAlloc(2));
    AppendCfPair(vfetch, MakeExec(6, 1, 0, true), {0, 0});
    AppendVertexFetch(vfetch, 1, 0, 0, 0, 6 /* k_8_8_8_8 */, 0, 2, 03210u, false);
    AppendVertexFetch(vfetch, 2, 0, 0, 0, 6 /* k_8_8_8_8 */, 1, 2, 03210u, true);
    AppendAlu(vfetch, 2 /* kMax */, 62 /* oPos */, 0b1111, true, 1, 0, true, 1, 0, true);
    AppendAlu(vfetch, 2 /* kMax */, 0 /* o0 */, 0b1111, true, 2, 0, true, 2, 0, true);
    struct Case {
      const char* name;
      xenos::ShaderType type;
      std::vector<uint32_t> ucode;
      uint64_t mod;
    } cases[] = {
        {"2D fetch", xenos::ShaderType::kPixel, fetch, 0x1u},
        {"two fetches", xenos::ShaderType::kPixel, TwoFetchesSameConstant(), 0x3u},
        {"vertex fetch", xenos::ShaderType::kVertex, vfetch, 0x1u},
    };
    for (const Case& c : cases) {
      INFO(c.name);
      auto res = TranslateUcode(c.type, c.ucode, c.mod);
      REQUIRE(res.ok);
      CHECK(CompileAt(device, res.source, true, c.type == xenos::ShaderType::kVertex) != nil);
    }
  }
}

TEST_CASE("Wave 9: translator helpers give the same bits at Metal 3.0 and 3.2 on the GPU",
          "[gpu][metal][msl_opt][msl_wave9]") {
  // The whole translated shader (its fragment entry included) plus a kernel that
  // drives its xe_tex_post (every format, sign mode and exponent) and the math the
  // emitter writes inline, over special values and a spread of bit patterns.
  std::vector<uint32_t> ucode;
  AppendCfPair(ucode, MakeExec(1, 2, 0b01u, true), MakeAlloc(0));
  AppendTexFetch2D(ucode, 0, 03210u, 0, 0, true);
  AppendAlu(ucode, 0 /* kAdd */, 0, 0b1111, true, 0, 0, true, 0, 0, true);
  auto res = TranslateUcode(xenos::ShaderType::kPixel, ucode, 0x1u);
  REQUIRE(res.ok);
  REQUIRE(Contains(res.source, "static inline float4 xe_tex_post("));
  constexpr uint32_t kOutPerThread = 8;
  const std::string source = res.source + R"MSL(
kernel void wave9_bits(device const float4* in [[buffer(0)]], device uint* out [[buffer(1)]],
                       uint i [[thread_position_in_grid]]) {
  float4 v = in[i];
  uint fmt = i & 63u;
  uint f3 = ((i >> 6) & 1u) | ((((i >> 7) & 63u)) << 13u);
  uint4 sg = uint4(i >> 13, i >> 14, i >> 15, i >> 12) & 3u;
  float4 t = xe_tex_post(v, sg, fmt, f3);
  float4 m = fma(v, v.yzwx, float4(-0.5f));
  float4 r = fast::rsqrt(abs(v)) + fast::exp2(v * 0.03125f) - fast::log2(abs(v.wzyx));
  float4 f = select(fast::floor(v), rint(v * 65536.0f) * (1.0f / 65536.0f), v < 0.0f) + fast::saturate(v) / (v.zxyw + 1.0f);
  device uint* o = out + i * 8u;
  o[0] = as_type<uint>(t.x); o[1] = as_type<uint>(t.w);
  o[2] = as_type<uint>(m.x); o[3] = as_type<uint>(m.y);
  o[4] = as_type<uint>(r.x); o[5] = as_type<uint>(r.z);
  o[6] = as_type<uint>(f.x); o[7] = as_type<uint>(f.w);
}
)MSL";
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      SKIP("no Metal device");
    }
    const uint32_t specials[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu,
                                 0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
                                 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x437F0000u,
                                 0x3F008100u, 0xC4000000u, 0x3F000000u, 0x3EC0C0C1u};
    constexpr uint32_t kCount = 1u << 16;
    std::vector<uint32_t> bits(kCount * 4);
    uint32_t x = 0x9E3779B9u;
    for (uint32_t i = 0; i < kCount * 4; ++i) {
      x ^= x << 13; x ^= x >> 17; x ^= x << 5;
      bits[i] = (i % 3 == 0) ? specials[x & 15u]
                             : (i % 3 == 1 ? std::bit_cast<uint32_t>(float(x & 0xFFFFu) / 65535.0f) : x);
    }
    id<MTLBuffer> in = [device newBufferWithBytes:bits.data() length:bits.size() * 4
                                          options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    std::vector<uint32_t> results[2];
    for (int v = 0; v < 2; ++v) {
      id<MTLLibrary> lib = CompileAt(device, source, v == 0);
      REQUIRE(lib != nil);
      NSError* err = nil;
      id<MTLComputePipelineState> pso = [device
          newComputePipelineStateWithFunction:[lib newFunctionWithName:@"wave9_bits"]
                                        error:&err];
      REQUIRE(pso != nil);
      id<MTLBuffer> out = [device newBufferWithLength:kCount * kOutPerThread * 4
                                              options:MTLResourceStorageModeShared];
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:pso];
      [enc setBuffer:in offset:0 atIndex:0];
      [enc setBuffer:out offset:0 atIndex:1];
      [enc dispatchThreads:MTLSizeMake(kCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
      [enc endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
      const auto* p = static_cast<const uint32_t*>(out.contents);
      results[v].assign(p, p + kCount * kOutPerThread);
    }
    uint32_t mismatches = 0;
    for (size_t i = 0; i < results[0].size(); ++i) {
      mismatches += results[0][i] != results[1][i];
    }
    CHECK(mismatches == 0u);
  }
}
