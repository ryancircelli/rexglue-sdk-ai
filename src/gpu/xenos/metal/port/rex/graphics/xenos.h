/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 * @modified    2026 - The Metal port's Xenos enums, constants and fetch constant layouts are the
 *              shared rex::xenos ones; this header only keeps the names the port spells
 *              differently.
 */

#pragma once

#include <algorithm>
#include <iterator>

#include <rex/assert.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/platform.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/state.h>

namespace rex::gpu::v10::xenos {

// Every enum, constant, helper and fetch constant layout of the port is the shared one, so values
// pass between the Metal driver and the shared GPU code without conversion.
using namespace ::rex::xenos;

// Shared spellings of the EDRAM constants.
constexpr uint32_t kEdramTileWidthSamples = ::rex::xenos::kEDRAMTileWidthSamples;
constexpr uint32_t kEdramTileHeightSamples = ::rex::xenos::kEDRAMTileHeightSamples;
constexpr uint32_t kEdramTileCount = ::rex::xenos::kEDRAMTileCount;
constexpr uint32_t kEdramSizeBytes = ::rex::xenos::kEDRAMSizeBytes;
using EdramMode = ::rex::xenos::EDRAMMode;

// Shared spellings of the fetch constant and sample counter layouts.
using xe_gpu_vertex_fetch_t = ::rex::xenos::VertexFetch;
using xe_gpu_texture_fetch_t = ::rex::xenos::TextureFetch;
using xe_gpu_memexport_stream_t = ::rex::xenos::MemExportStream;
using xe_gpu_depth_sample_counts = ::rex::xenos::DepthSampleCounts;

inline uint16_t GpuSwap(uint16_t value, Endian endianness) {
  return ::rex::xenos::GPUSwap(value, endianness);
}
inline uint32_t GpuSwap(uint32_t value, Endian endianness) {
  return ::rex::xenos::GPUSwap(value, endianness);
}
inline float GpuSwap(float value, Endian endianness) {
  return ::rex::xenos::GPUSwap(value, endianness);
}
inline uint32_t GpuToCpu(uint32_t p) { return ::rex::xenos::GPUToCPU(p); }
inline uint32_t CpuToGpu(uint32_t p) { return ::rex::xenos::CPUToGPU(p); }

#define XE_GPU_MAKE_TEXTURE_SWIZZLE(x, y, z, w)                \
  (((rex::gpu::v10::xenos::XE_GPU_TEXTURE_SWIZZLE_##x) << 0) | \
   ((rex::gpu::v10::xenos::XE_GPU_TEXTURE_SWIZZLE_##y) << 3) | \
   ((rex::gpu::v10::xenos::XE_GPU_TEXTURE_SWIZZLE_##z) << 6) | \
   ((rex::gpu::v10::xenos::XE_GPU_TEXTURE_SWIZZLE_##w) << 9))
typedef enum {
  XE_GPU_TEXTURE_SWIZZLE_X = 0,
  XE_GPU_TEXTURE_SWIZZLE_R = 0,
  XE_GPU_TEXTURE_SWIZZLE_Y = 1,
  XE_GPU_TEXTURE_SWIZZLE_G = 1,
  XE_GPU_TEXTURE_SWIZZLE_Z = 2,
  XE_GPU_TEXTURE_SWIZZLE_B = 2,
  XE_GPU_TEXTURE_SWIZZLE_W = 3,
  XE_GPU_TEXTURE_SWIZZLE_A = 3,
  XE_GPU_TEXTURE_SWIZZLE_0 = 4,
  XE_GPU_TEXTURE_SWIZZLE_1 = 5,
  XE_GPU_TEXTURE_SWIZZLE_RRRR = XE_GPU_MAKE_TEXTURE_SWIZZLE(R, R, R, R),
  XE_GPU_TEXTURE_SWIZZLE_RGGG = XE_GPU_MAKE_TEXTURE_SWIZZLE(R, G, G, G),
  XE_GPU_TEXTURE_SWIZZLE_RGBB = XE_GPU_MAKE_TEXTURE_SWIZZLE(R, G, B, B),
  XE_GPU_TEXTURE_SWIZZLE_RGBA = XE_GPU_MAKE_TEXTURE_SWIZZLE(R, G, B, A),
  XE_GPU_TEXTURE_SWIZZLE_0000 = XE_GPU_MAKE_TEXTURE_SWIZZLE(0, 0, 0, 0),
} XE_GPU_TEXTURE_SWIZZLE;

static uint32_t GpuSwapInline(uint32_t value, Endian endianness) {
  switch (endianness) {
    default:
    case Endian::kNone:
      return value;
    case Endian::k8in16:
      return ((value << 8) & 0xFF00FF00) | ((value >> 8) & 0x00FF00FF);
    case Endian::k8in32:
      return rex::byte_swap(value);
    case Endian::k16in32:
      return ((value >> 16) & 0xFFFF) | (value << 16);
  }
}

static const char* const g_primtype_human_names[] = {"none",
                                                     "point list",
                                                     "line list",
                                                     "line strip",
                                                     "triangle list",
                                                     "triangle fan",
                                                     "triangle strip",
                                                     "triangle with flags",
                                                     "rectangle list",
                                                     "unused1",
                                                     "unused2",
                                                     "unused3",
                                                     "line loop",
                                                     "quad list",
                                                     "quad strip",
                                                     "polygon",
                                                     "2D copy rect list v0",
                                                     "2D copy rect list v1",
                                                     "2D copy rect list v2",
                                                     "2D copy rect list v3",
                                                     "2D fillrect list",
                                                     "2D line strip",
                                                     "2D triangle strip"};

inline const char* GetPrimitiveTypeEnglishDescription(xenos::PrimitiveType prim_type) {
  auto index = static_cast<uint32_t>(prim_type);
  return index < std::size(g_primtype_human_names) ? g_primtype_human_names[index]
                                                   : "patch/unknown";
}

}  // namespace rex::gpu::v10::xenos
