// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

namespace rex::gpu::v10::metal {

// Copies |count| 32-bit words from |src_ptr| to |dest_ptr| while byte-swapping
// each 32-bit word. Safe for arbitrary byte alignment of both pointers.
inline void CopyAndSwap32UnalignedNeon(void* dest_ptr, const void* src_ptr,
                                       size_t count) {
  auto* dst = static_cast<uint8_t*>(dest_ptr);
  const auto* src = static_cast<const uint8_t*>(src_ptr);
  size_t i = 0;

#if defined(__aarch64__) || defined(_M_ARM64)
  while (count - i >= 16) {
    const uint8_t* s = src + i * 4;
    uint8_t* d = dst + i * 4;
    const uint8x16_t v0 = vld1q_u8(s);
    const uint8x16_t v1 = vld1q_u8(s + 16);
    const uint8x16_t v2 = vld1q_u8(s + 32);
    const uint8x16_t v3 = vld1q_u8(s + 48);
    vst1q_u8(d, vrev32q_u8(v0));
    vst1q_u8(d + 16, vrev32q_u8(v1));
    vst1q_u8(d + 32, vrev32q_u8(v2));
    vst1q_u8(d + 48, vrev32q_u8(v3));
    i += 16;
  }
  for (; i + 4 <= count; i += 4) {
    const uint8_t* s = src + i * 4;
    uint8_t* d = dst + i * 4;
    vst1q_u8(d, vrev32q_u8(vld1q_u8(s)));
  }
#endif

  for (; i < count; ++i) {
    uint32_t word;
    std::memcpy(&word, src + i * 4, sizeof(word));
    word = __builtin_bswap32(word);
    std::memcpy(dst + i * 4, &word, sizeof(word));
  }
}

}  // namespace rex::gpu::v10::metal
