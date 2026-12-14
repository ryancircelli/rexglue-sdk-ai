// SPDX-License-Identifier: BSD-3-Clause

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

#include <rex/memory/endian.h>

#include "gpu/xenos/metal/port/rex/graphics/metal/metal_neon_swap.h"

namespace {

constexpr size_t kGuardBytes = 32;
constexpr uint8_t kGuardFill = 0xA5;

std::vector<uint8_t> ScalarReferenceSwap32(const uint8_t* src, size_t count) {
  std::vector<uint8_t> out(count * 4);
  for (size_t i = 0; i < count; ++i) {
    uint32_t word = 0;
    std::memcpy(&word, src + i * 4, sizeof(word));
    word = __builtin_bswap32(word);
    std::memcpy(out.data() + i * 4, &word, sizeof(word));
  }
  return out;
}

std::vector<uint8_t> DeterministicRandomBytes(size_t size, uint32_t seed) {
  std::mt19937 rng(seed);
  std::vector<uint8_t> buf(size);
  for (uint8_t& b : buf) {
    b = static_cast<uint8_t>(rng());
  }
  return buf;
}

using Swap32Fn = void (*)(void*, const void*, size_t);

void VerifyUnalignedSwap32(Swap32Fn fn, const char* label) {
  constexpr std::array<size_t, 26> kCounts = {
      0,  1,  2,  3,  4,  5,  6,  7,  8,  12, 15, 16,  17,
      18, 19, 20, 31, 32, 33, 63, 64, 65, 127, 128, 129, 256};

  for (const size_t count : kCounts) {
    const size_t byte_len = count * 4;
    const std::vector<uint8_t> payload =
        DeterministicRandomBytes(byte_len, 0xB10C0000u + static_cast<uint32_t>(count));
    const std::vector<uint8_t> expected =
        ScalarReferenceSwap32(payload.data(), count);

    // Exhaustive 16x16 alignment matrix for small/medium sizes and representative
    // aligned + unaligned offsets for large counts.
    const std::array<size_t, 5> kLargeOffsets = {0, 1, 3, 4, 15};
    const bool exhaustive = count <= 33;
    const size_t src_limit = exhaustive ? 16 : kLargeOffsets.size();
    const size_t dst_limit = exhaustive ? 16 : kLargeOffsets.size();

    for (size_t si = 0; si < src_limit; ++si) {
      const size_t src_off = exhaustive ? si : kLargeOffsets[si];
      for (size_t di = 0; di < dst_limit; ++di) {
        const size_t dst_off = exhaustive ? di : kLargeOffsets[di];
        std::vector<uint8_t> src_buf(kGuardBytes + byte_len + kGuardBytes, 0x5A);
        if (byte_len) {
          std::copy(payload.begin(), payload.end(),
                    src_buf.data() + kGuardBytes + src_off);
        }
        std::vector<uint8_t> dst_buf(kGuardBytes + byte_len + kGuardBytes, kGuardFill);
        std::vector<uint8_t> want_buf(dst_buf.size(), kGuardFill);
        if (byte_len) {
          std::copy(expected.begin(), expected.end(),
                    want_buf.data() + kGuardBytes + dst_off);
        }

        fn(dst_buf.data() + kGuardBytes + dst_off,
           src_buf.data() + kGuardBytes + src_off, count);

        INFO(label << " count=" << count << " src_off=" << src_off
                   << " dst_off=" << dst_off);
        REQUIRE(dst_buf == want_buf);
      }
    }
  }
}

}  // namespace

REX_TEST_CASE("ARM64 NEON CopyAndSwap32UnalignedNeon matches scalar bswap32",
              "[gpu][byte_swap][neon_swap]") {
  VerifyUnalignedSwap32(rex::gpu::v10::metal::CopyAndSwap32UnalignedNeon,
                        "CopyAndSwap32UnalignedNeon");
}

REX_TEST_CASE("ARM64 NEON copy_and_swap_32_unaligned matches scalar bswap32",
              "[gpu][byte_swap][neon_swap]") {
  VerifyUnalignedSwap32(rex::memory::copy_and_swap_32_unaligned,
                        "copy_and_swap_32_unaligned");
}

REX_TEST_CASE("ARM64 NEON copy_and_swap_32_aligned matches scalar bswap32",
              "[gpu][byte_swap][neon_swap]") {
  constexpr std::array<size_t, 12> kCounts = {0, 1, 3, 4, 15, 16, 17, 31, 32, 33, 64, 1024};
  for (const size_t count : kCounts) {
    const size_t byte_len = count * 4;
    const std::vector<uint8_t> payload =
        DeterministicRandomBytes(byte_len, 0xA1160000u + static_cast<uint32_t>(count));
    const std::vector<uint8_t> expected =
        ScalarReferenceSwap32(payload.data(), count);
    alignas(16) std::array<uint8_t, 1024 * 4 + 32> src_buf{};
    alignas(16) std::array<uint8_t, 1024 * 4 + 32> dst_buf{};
    dst_buf.fill(kGuardFill);
    if (byte_len) {
      std::copy(payload.begin(), payload.end(), src_buf.data());
    }
    rex::memory::copy_and_swap_32_aligned(dst_buf.data(), src_buf.data(), count);
    INFO("copy_and_swap_32_aligned count=" << count);
    REQUIRE(std::equal(expected.begin(), expected.end(), dst_buf.data()));
    REQUIRE(std::all_of(dst_buf.data() + byte_len, dst_buf.data() + dst_buf.size(),
                        [](uint8_t b) { return b == kGuardFill; }));
  }
}
