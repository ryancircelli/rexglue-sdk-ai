/**
 * @file        tests/unit/ppc/multiply_add_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <span>

#include "rex_test.h"

#include <rex/ppc/context.h>
#include <rex/ppc/fpu.h>

#include "multiply_add_cases.h"
#include "multiply_add_nj0_cases.h"

namespace {

using MultiplyAddFunction = simde__m128 (*)(simde__m128, simde__m128, simde__m128);

/** Takes the cases of each vector at the given stride. */
template <MultiplyAddFunction MultiplyAdd>
void CheckLanes(std::span<const MultiplyAddCase> cases, size_t stride) {
  for (size_t first = 0; first < cases.size(); ++first) {
    alignas(16) u32 a[4];
    alignas(16) u32 b[4];
    alignas(16) u32 c[4];
    alignas(16) u32 out[4];
    const MultiplyAddCase* picked[4];
    for (size_t lane = 0; lane < 4; ++lane) {
      picked[lane] = &cases[(first + lane * stride) % cases.size()];
      a[lane] = picked[lane]->a;
      b[lane] = picked[lane]->b;
      c[lane] = picked[lane]->c;
    }
    const auto load = [](const u32* words) {
      return simde_mm_castsi128_ps(
          simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(words)));
    };
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(out),
                         simde_mm_castps_si128(MultiplyAdd(load(a), load(b), load(c))));
    for (size_t lane = 0; lane < 4; ++lane) {
      CAPTURE(lane, picked[lane]->a, picked[lane]->b, picked[lane]->c);
      CHECK(out[lane] == picked[lane]->out);
    }
  }
}

/** Returns the next splitmix64 output. */
u64 Next(u64& state) {
  u64 z = (state += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

/** Builds an f32 from a random draw and a biased exponent of 0 through 255. */
u32 Compose(u64 draw, u32 exponent) {
  return (static_cast<u32>(draw >> 40) & 0x80000000u) | (exponent << 23) |
         (static_cast<u32>(draw) & 0x7FFFFFu);
}

template <bool Negate>
bool SameAsFull(const std::array<u32, 4>& a, const std::array<u32, 4>& b,
                const std::array<u32, 4>& c, bool flush) {
  const auto load = [](const std::array<u32, 4>& words) {
    return simde_mm_castsi128_ps(
        simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(words.data())));
  };
  std::array<u32, 4> fast;
  std::array<u32, 4> full;
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(fast.data()),
                        simde_mm_castps_si128(rex::ppc::simd::detail::MultiplyAdd<Negate>(
                            load(a), load(b), load(c), flush)));
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(full.data()),
                        simde_mm_castps_si128(rex::ppc::simd::detail::MultiplyAddFull<Negate>(
                            load(a), load(b), load(c), flush)));
  return fast == full;
}

/** Uses random operands where the addend exponent is near the product exponent. */
template <bool Negate>
void CheckAgainstFull(bool flush) {
  u64 state = 0x1234ABCDull + (Negate ? 1 : 0) + (flush ? 2 : 0);
  for (const char* name = REXGLUE_BUILD_CONFIG; *name; ++name) {
    state = state * 131 + static_cast<u64>(*name);
  }
  constexpr u32 kSpecial[] = {0, 1, 2, 126, 127, 253, 254, 255};
  for (size_t i = 0; i < 25000; ++i) {
    std::array<u32, 4> a;
    std::array<u32, 4> b;
    std::array<u32, 4> c;
    for (size_t lane = 0; lane < 4; ++lane) {
      const u64 mode = Next(state) % 16;
      u32 ea = 1 + static_cast<u32>(Next(state) % 254);
      u32 eb = 1 + static_cast<u32>(Next(state) % 254);
      if (mode < 12) {
        ea = 60 + static_cast<u32>(Next(state) % 130);
        eb = 60 + static_cast<u32>(Next(state) % 130);
      }
      i32 ec = static_cast<i32>(ea) + static_cast<i32>(eb) - 127 - 8 +
               static_cast<i32>(Next(state) % 40);
      if (mode >= 12 || ec < 0 || ec > 255) {
        ec = static_cast<i32>(1 + Next(state) % 254);
      }
      a[lane] = Compose(Next(state), ea);
      b[lane] = Compose(Next(state), eb);
      c[lane] = Compose(Next(state), static_cast<u32>(ec));
      if (mode == 15) {
        std::array<u32, 4>* picked[] = {&a, &b, &c};
        (*picked[Next(state) % 3])[lane] = Compose(Next(state), kSpecial[Next(state) % 8]);
      }
    }
    if (const bool same = SameAsFull<Negate>(a, b, c, flush); !same) {
      CAPTURE(i, flush, a, b, c);
      REQUIRE(same);
    }
  }
}

/** Uses operands at or below the smallest normal. */
template <bool Negate>
void CheckTinyAgainstFull() {
  u64 state = 0x7157AB1Eull + (Negate ? 1 : 0);
  for (const char* name = REXGLUE_BUILD_CONFIG; *name; ++name) {
    state = state * 131 + static_cast<u64>(*name);
  }
  const auto mantissa = [&state]() -> u32 {
    switch (Next(state) % 4) {
      case 0:
        return 0;
      case 1:
        return 0x7FFFFF;
      case 2:
        return 1;
      default:
        return static_cast<u32>(Next(state)) & 0x7FFFFF;
    }
  };
  for (size_t i = 0; i < 25000; ++i) {
    std::array<u32, 4> a;
    std::array<u32, 4> b;
    std::array<u32, 4> c;
    for (size_t lane = 0; lane < 4; ++lane) {
      const u32 ea = 1 + static_cast<u32>(Next(state) % 253);
      const i32 wanted = 128 - static_cast<i32>(ea) + static_cast<i32>(Next(state) % 9) - 4;
      const u32 eb = static_cast<u32>(wanted < 0 ? 0 : (wanted > 254 ? 254 : wanted));
      u32 ec = 0;
      switch (Next(state) % 4) {
        case 0:
          ec = 0;
          break;
        case 1:
          ec = static_cast<u32>(Next(state) % 4);
          break;
        case 2:
          ec = ea + eb >= 127 + 25 ? ea + eb - 127 - 24 + static_cast<u32>(Next(state) % 3) : 0;
          break;
        default:
          ec = static_cast<u32>(Next(state) % 8);
          break;
      }
      a[lane] = (static_cast<u32>(Next(state) >> 40) & 0x80000000u) | (ea << 23) | mantissa();
      b[lane] = (static_cast<u32>(Next(state) >> 40) & 0x80000000u) | (eb << 23) | mantissa();
      c[lane] = (static_cast<u32>(Next(state) >> 40) & 0x80000000u) | (ec << 23) | mantissa();
    }
    if (const bool same = SameAsFull<Negate>(a, b, c, true); !same) {
      CAPTURE(i, a, b, c);
      REQUIRE(same);
    }
  }
}

class HostFlushScope {
 public:
  explicit HostFlushScope(bool on) : saved_(rex::ppc::FPSCRRegister::Platform::GetCSR()) {
    constexpr u32 kFlushMask = static_cast<u32>(rex::ppc::FPSCRRegister::kFlushMask);
    rex::ppc::FPSCRRegister::Platform::SetCSR(on ? (saved_ | kFlushMask) : (saved_ & ~kFlushMask));
  }
  ~HostFlushScope() { rex::ppc::FPSCRRegister::Platform::SetCSR(saved_); }
  HostFlushScope(const HostFlushScope&) = delete;
  HostFlushScope& operator=(const HostFlushScope&) = delete;

 private:
  u32 saved_;
};

}  // namespace

REX_TEST_CASE("MultiplyAdd matches the full path with host flush bits off", "[ppc][multiply_add]") {
  HostFlushScope scope(false);
  CheckAgainstFull<false>(true);
  CheckAgainstFull<true>(true);
}

REX_TEST_CASE("MultiplyAdd matches the full path with host flush bits on", "[ppc][multiply_add]") {
  HostFlushScope scope(true);
  CheckAgainstFull<false>(true);
  CheckAgainstFull<true>(true);
}

REX_TEST_CASE("MultiplyAdd matches the full path at the smallest normal with host flush bits off",
              "[ppc][multiply_add]") {
  HostFlushScope scope(false);
  CheckTinyAgainstFull<false>();
  CheckTinyAgainstFull<true>();
}

REX_TEST_CASE("MultiplyAdd matches the full path at the smallest normal with host flush bits on",
              "[ppc][multiply_add]") {
  HostFlushScope scope(true);
  CheckTinyAgainstFull<false>();
  CheckTinyAgainstFull<true>();
}

REX_TEST_CASE("MultiplyAdd matches the sampled results whatever the host flush bits are",
              "[ppc][multiply_add]") {
  for (const bool host_flush : {false, true}) {
    HostFlushScope scope(host_flush);
    CAPTURE(host_flush);
    CheckLanes<rex::ppc::simd::MultiplyAdd>(kMultiplyAddCases, 1);
    CheckLanes<rex::ppc::simd::NegativeMultiplySubtract>(kNegativeMultiplySubtractCases, 1);
  }
}

REX_TEST_CASE("MultiplyAdd matches the full path over exponents near the exact range",
              "[ppc][multiply_add]") {
  CheckAgainstFull<false>(true);
  CheckAgainstFull<false>(false);
}

REX_TEST_CASE("NegativeMultiplySubtract matches the full path over exponents near the exact range",
              "[ppc][multiply_add]") {
  CheckAgainstFull<true>(true);
  CheckAgainstFull<true>(false);
}

REX_TEST_CASE("MultiplyAdd matches the full path at every exponent gap", "[ppc][multiply_add]") {
  u64 state = 99;
  for (i32 gap = -10; gap <= 34; ++gap) {
    for (size_t i = 0; i < 4000; ++i) {
      const u32 ea = 100 + static_cast<u32>(Next(state) % 50);
      const u32 eb = 100 + static_cast<u32>(Next(state) % 50);
      const u32 ec = static_cast<u32>(static_cast<i32>(ea + eb) - 127 - gap);
      const std::array<u32, 4> a{Compose(Next(state), ea), Compose(Next(state), ea),
                                 Compose(Next(state), ea), Compose(Next(state), ea)};
      const std::array<u32, 4> b{Compose(Next(state), eb), Compose(Next(state), eb),
                                 Compose(Next(state), eb), Compose(Next(state), eb)};
      const std::array<u32, 4> c{Compose(Next(state), ec), Compose(Next(state), ec),
                                 Compose(Next(state), ec), Compose(Next(state), ec)};
      const bool same_add = SameAsFull<false>(a, b, c, true);
      const bool same_subtract = SameAsFull<true>(a, b, c, true);
      if (!same_add || !same_subtract) {
        CAPTURE(gap, a, b, c);
        REQUIRE(same_add);
        REQUIRE(same_subtract);
      }
    }
  }
}

REX_TEST_CASE("MultiplyAdd keeps each lane apart in a mixed vector", "[ppc][multiply_add]") {
  CheckLanes<rex::ppc::simd::MultiplyAdd>(kMultiplyAddCases, 97);
}

REX_TEST_CASE("NegativeMultiplySubtract keeps each lane apart in a mixed vector",
              "[ppc][multiply_add]") {
  CheckLanes<rex::ppc::simd::NegativeMultiplySubtract>(kNegativeMultiplySubtractCases, 97);
}

REX_TEST_CASE("MultiplyAdd and NegativeMultiplySubtract keep denormals when VSCR NJ is clear",
              "[ppc][multiply_add]") {
  const auto load = [](const std::array<u32, 4>& words) {
    alignas(16) std::array<u32, 4> host;
    for (size_t i = 0; i < 4; ++i) {
      host[3 - i] = words[i];
    }
    return simde_mm_castsi128_ps(
        simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(host.data())));
  };
  for (const MultiplyAddNJ0Case& expected : kMultiplyAddNJ0Cases) {
    const simde__m128 result =
        expected.negate ? rex::ppc::simd::NegativeMultiplySubtract(
                              load(expected.a), load(expected.b), load(expected.c), false)
                        : rex::ppc::simd::MultiplyAdd(load(expected.a), load(expected.b),
                                                      load(expected.c), false);
    alignas(16) std::array<u32, 4> host;
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(host.data()),
                         simde_mm_castps_si128(result));
    for (size_t i = 0; i < 4; ++i) {
      CAPTURE(expected.negate, i, expected.a[i], expected.b[i], expected.c[i]);
      CHECK(host[3 - i] == expected.out[i]);
    }
  }
}

namespace {

u32 EvalMaddLane(u32 a, u32 b, u32 c, bool negate, bool non_java) {
  const auto splat = [](u32 bits) {
    return simde_mm_castsi128_ps(simde_mm_set1_epi32(static_cast<i32>(bits)));
  };
  const simde__m128 res =
      negate ? rex::ppc::simd::NegativeMultiplySubtract(splat(a), splat(b), splat(c), non_java)
             : rex::ppc::simd::MultiplyAdd(splat(a), splat(b), splat(c), non_java);
  return static_cast<u32>(simde_mm_cvtsi128_si32(simde_mm_castps_si128(res)));
}

}  // namespace

REX_TEST_CASE("FMA edge cases: signed zeros, infinities, NaN priority, subnormals, ties, and fused precision",
              "[ppc][fpu][multiply_add]") {
  constexpr u32 kPosZero = 0x00000000u;
  constexpr u32 kNegZero = 0x80000000u;
  constexpr u32 kPosOne = 0x3F800000u;
  constexpr u32 kNegOne = 0xBF800000u;
  constexpr u32 kPosInf = 0x7F800000u;
  constexpr u32 kNegInf = 0xFF800000u;
  constexpr u32 kQNaN = 0x7FC00000u;
  constexpr u32 kMinNorm = 0x00800000u;
  constexpr u32 kNegMinNorm = 0x80800000u;
  constexpr u32 kSubnorm = 0x00000001u;
  constexpr u32 kNegSubnorm = 0x80000001u;

  for (const bool host_flush : {false, true}) {
    HostFlushScope scope(host_flush);
    CAPTURE(host_flush);

    // 1. Signed zero rules for vmaddfp (a*b + c) and vnmsubfp (-(a*b - c))
    CHECK(EvalMaddLane(kPosZero, kPosOne, kPosZero, false, true) == kPosZero);
    CHECK(EvalMaddLane(kNegZero, kPosOne, kNegZero, false, true) == kNegZero);
    CHECK(EvalMaddLane(kPosZero, kPosOne, kNegZero, false, true) == kPosZero);
    CHECK(EvalMaddLane(kPosOne, kPosOne, kNegOne, false, true) == kPosZero);
    CHECK(EvalMaddLane(kPosOne, kPosOne, kPosOne, true, true) == kNegZero);
    CHECK(EvalMaddLane(kNegZero, kPosOne, kPosZero, true, true) == kPosZero);
    CHECK(EvalMaddLane(kPosZero, kPosOne, kNegZero, true, true) == kNegZero);
    CHECK(EvalMaddLane(kNegZero, kPosOne, kNegZero, true, true) == kNegZero);

    // 2. Infinity arithmetic and invalid operations
    CHECK(EvalMaddLane(kPosInf, kPosOne, kPosOne, false, true) == kPosInf);
    CHECK(EvalMaddLane(kNegInf, kPosOne, kPosOne, false, true) == kNegInf);
    CHECK(EvalMaddLane(kPosInf, kPosOne, kNegInf, false, true) == kQNaN);
    CHECK(EvalMaddLane(kPosInf, kPosZero, kPosOne, false, true) == kQNaN);
    CHECK(EvalMaddLane(kPosInf, kPosOne, kPosInf, true, true) == kQNaN);
    CHECK(EvalMaddLane(kPosInf, kPosOne, kNegInf, true, true) == kNegInf);

    // 3. NaN payload quieting and PowerPC priority (a > c > b)
    constexpr u32 kSNaNA = 0x7F80000Au;
    constexpr u32 kSNaNB = 0x7F80000Bu;
    constexpr u32 kSNaNC = 0x7F80000Cu;
    CHECK(EvalMaddLane(kSNaNA, kSNaNB, kSNaNC, false, true) == (kSNaNA | 0x00400000u));
    CHECK(EvalMaddLane(kPosOne, kSNaNB, kSNaNC, false, true) == (kSNaNC | 0x00400000u));
    CHECK(EvalMaddLane(kPosOne, kSNaNB, kPosOne, false, true) == (kSNaNB | 0x00400000u));
    CHECK(EvalMaddLane(kSNaNA, kSNaNB, kSNaNC, true, true) == (kSNaNA | 0x00400000u));
    CHECK(EvalMaddLane(kPosOne, kSNaNB, kSNaNC, true, true) == (kSNaNC | 0x00400000u));

    // 4. Subnormal input/output flushing (NJ=1) vs preservation (NJ=0)
    // (1 - 2^-24) * 2^-126 + 0 = 2^-126 - 2^-150: tiny before rounding -> 0 in NJ=1, rounds to
    // 2^-126 in NJ=0 (when host flush mode matches VSCR NJ == 0).
    constexpr u32 kOneMinusHalfUlp = 0x3F7FFFFFu;
    constexpr u32 kNegOneMinusHalfUlp = 0xBF7FFFFFu;
    CHECK(EvalMaddLane(kOneMinusHalfUlp, kMinNorm, kPosZero, false, true) == kPosZero);
    CHECK(EvalMaddLane(kNegOneMinusHalfUlp, kMinNorm, kPosZero, false, true) == kNegZero);
    CHECK(EvalMaddLane(kSubnorm, kPosInf, kPosZero, false, true) == kQNaN);
    CHECK(EvalMaddLane(kNegSubnorm, kPosOne, kPosZero, false, true) == kPosZero);
    if (!host_flush) {
      CHECK(EvalMaddLane(kOneMinusHalfUlp, kMinNorm, kPosZero, false, false) == kMinNorm);
      CHECK(EvalMaddLane(kNegOneMinusHalfUlp, kMinNorm, kPosZero, false, false) == kNegMinNorm);
      CHECK(EvalMaddLane(kSubnorm, kPosInf, kPosZero, false, false) == kPosInf);
      CHECK(EvalMaddLane(kNegSubnorm, kPosOne, kPosZero, false, false) == kNegSubnorm);
    }

    // 5. Rounding ties-to-even (exact half-ULP tie)
    // a = 1.0, b = 1.0 + 2^-23 (0x3F800001), c = 2^-24 (0x33800000):
    // exact = 1 + 3*2^-24 -> halfway between 1+2^-23 (odd) and 1+2*2^-23 (even) -> rounds to even!
    constexpr u32 kHalfUlp = 0x33800000u;
    CHECK(EvalMaddLane(kPosOne, 0x3F800001u, kHalfUlp, false, true) == 0x3F800002u);
    // exact = 1 + 1*2^-24 -> halfway between 1.0 (even) and 1+2^-23 (odd) -> rounds to even (1.0)!
    CHECK(EvalMaddLane(kPosOne, kPosOne, kHalfUlp, false, true) == kPosOne);

    // 6. True fused single-rounding precision vs unfused double rounding
    // (1 + 2^-23) * (1 - 2^-23) - 1 = -2^-46 (0xA8800000).
    // Unfused mul rounds (1 + 2^-23)*(1 - 2^-23) to 1.0, then 1.0 - 1.0 = 0.0 (WRONG!).
    constexpr u32 kOnePlusUlp = 0x3F800001u;
    constexpr u32 kOneMinusUlp = 0x3F7FFFFEu;  // 1 - 2^-23
    constexpr u32 kExpectedFused = 0xA8800000u;  // -2^-46
    constexpr u32 kExpectedNegFused = 0x28800000u;  // +2^-46
    const float unfused = (std::bit_cast<float>(kOnePlusUlp) * std::bit_cast<float>(kOneMinusUlp)) +
                          std::bit_cast<float>(kNegOne);
    CHECK(std::bit_cast<u32>(unfused) == kPosZero);
    CHECK(EvalMaddLane(kOnePlusUlp, kOneMinusUlp, kNegOne, false, true) == kExpectedFused);
    CHECK(EvalMaddLane(kOnePlusUlp, kOneMinusUlp, kPosOne, true, true) == kExpectedNegFused);
    // Also verify scalar double-precision FMA (fmadd / fmsub / fnmadd / fnmsub)
    const double da = std::bit_cast<double>(0x3FF0000000000001ull);  // 1 + 2^-52
    const double db = std::bit_cast<double>(0x3FEFFFFFFFFFFFFEull);  // 1 - 2^-52
    const double expected_d = -std::ldexp(1.0, -104);
    CHECK(std::fma(da, db, -1.0) == expected_d);
    CHECK(-std::fma(da, db, -1.0) == -expected_d);
    CHECK(std::fma(da, -db, 1.0) == -expected_d);
    CHECK(-std::fma(da, -db, 1.0) == expected_d);
  }
}

REX_TEST_CASE("CRRegister::SetFromMask handles all-true, all-false, and mixed sign masks",
              "[ppc][fpu][context]") {
  rex::ppc::CRRegister cr{};

  // 4x f32 masks (imm == 0xF)
  cr.SetFromMask(simde_mm_set_ps(-0.0f, -1.0f, -42.0f, -0.5f), 0xF);
  CHECK(cr.lt == 1);
  CHECK(cr.gt == 0);
  CHECK(cr.eq == 0);
  CHECK(cr.so == 0);

  cr.SetFromMask(simde_mm_set_ps(0.0f, 1.0f, 42.0f, 0.5f), 0xF);
  CHECK(cr.lt == 0);
  CHECK(cr.gt == 0);
  CHECK(cr.eq == 1);
  CHECK(cr.so == 0);

  cr.SetFromMask(simde_mm_set_ps(-1.0f, 1.0f, -1.0f, 0.0f), 0xF);
  CHECK(cr.lt == 0);
  CHECK(cr.gt == 0);
  CHECK(cr.eq == 0);
  CHECK(cr.so == 0);

  // 16x i8 masks (imm == 0xFFFF)
  cr.SetFromMask(simde_mm_set1_epi8(static_cast<i8>(0x80)), 0xFFFF);
  CHECK(cr.lt == 1);
  CHECK(cr.eq == 0);

  cr.SetFromMask(simde_mm_set1_epi8(static_cast<i8>(0x7F)), 0xFFFF);
  CHECK(cr.lt == 0);
  CHECK(cr.eq == 1);

  cr.SetFromMask(simde_mm_set_epi8(-1, -1, -1, -1, -1, -1, -1, 0, -1, -1, -1, -1, -1, -1, -1, -1),
                 0xFFFF);
  CHECK(cr.lt == 0);
  CHECK(cr.eq == 0);
}
