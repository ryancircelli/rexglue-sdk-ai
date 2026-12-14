// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

#include "rex_test.h"

#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

#include "gpu/xenos/metal/port/rex/graphics/metal/metal_page_mark_tracker.h"
#include "gpu/xenos/metal/port/rex/graphics/metal/metal_shader_addr_cache.h"

namespace {

using rex::gpu::v10::metal::PageSubmissionMarkTracker;
using rex::gpu::v10::metal::PhysicalShaderCache;

}  // namespace

REX_TEST_CASE("PhysicalShaderCache hit, miss, type/size key, and write-watch invalidation",
              "[gpu][metal_w4][shader_cache]") {
  constexpr uint32_t kBufferSize = 512u << 20;
  constexpr uint32_t kPageSizeLog2 = 14;  // 16 KB host pages
  constexpr uint32_t kPageSize = 1u << kPageSizeLog2;

  PhysicalShaderCache cache;
  REQUIRE_FALSE(cache.initialized());
  REQUIRE(cache.Lookup(0, 0x1000, 64) == nullptr);

  cache.Initialize(kBufferSize, kPageSizeLog2);
  REQUIRE(cache.initialized());

  int dummy_vs_a = 1;
  int dummy_ps_a = 2;
  int dummy_vs_b = 3;

  // Store a vertex shader spanning a host page boundary.
  const uint32_t addr_a = kPageSize - 16u;
  const uint32_t dwords_a = 32u;  // 128 bytes: spans page 0 and page 1
  const uint64_t gen0 = cache.MarkWatchedPagesLocked(addr_a, dwords_a * 4u);
  REQUIRE(gen0 != 0);
  REQUIRE(cache.StoreLocked(0, addr_a, dwords_a, gen0, &dummy_vs_a));

  // Exact match hits; different shader type or dword count misses.
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == &dummy_vs_a);
  REQUIRE(cache.Lookup(1, addr_a, dwords_a) == nullptr);
  REQUIRE(cache.Lookup(0, addr_a, dwords_a + 1u) == nullptr);
  REQUIRE(cache.Lookup(0, addr_a + 4u, dwords_a) == nullptr);

  // Same address with different shader_type coexists cleanly.
  const uint64_t gen1 = cache.MarkWatchedPagesLocked(addr_a, dwords_a * 4u);
  REQUIRE(gen1 == gen0);
  REQUIRE(cache.StoreLocked(1, addr_a, dwords_a, gen1, &dummy_ps_a));
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == &dummy_vs_a);
  REQUIRE(cache.Lookup(1, addr_a, dwords_a) == &dummy_ps_a);

  // Store a second shader far away (page 200).
  const uint32_t addr_b = 200u * kPageSize + 256u;
  const uint32_t dwords_b = 64u;
  const uint64_t gen_b = cache.MarkWatchedPagesLocked(addr_b, dwords_b * 4u);
  REQUIRE(cache.StoreLocked(0, addr_b, dwords_b, gen_b, &dummy_vs_b));
  REQUIRE(cache.Lookup(0, addr_b, dwords_b) == &dummy_vs_b);

  // Non-overlapping writes on unwatched pages must NOT invalidate the cache.
  REQUIRE_FALSE(cache.OnRangeInvalidatedLocked(2u * kPageSize, 199u * kPageSize - 1u));
  REQUIRE_FALSE(cache.OnRangeInvalidatedLocked(201u * kPageSize, 250u * kPageSize - 1u));
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == &dummy_vs_a);
  REQUIRE(cache.Lookup(0, addr_b, dwords_b) == &dummy_vs_b);

  // Write touching the second page of shader A MUST invalidate.
  REQUIRE(cache.OnRangeInvalidatedLocked(kPageSize + 100u, kPageSize + 103u));
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == nullptr);
  REQUIRE(cache.Lookup(1, addr_a, dwords_a) == nullptr);
  REQUIRE(cache.Lookup(0, addr_b, dwords_b) == nullptr);

  // Stale generation store (write raced during hashing) MUST be rejected.
  REQUIRE_FALSE(cache.StoreLocked(0, addr_a, dwords_a, gen0, &dummy_vs_a));
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == nullptr);

  // Re-inserting with the fresh generation succeeds and full invalidate clears.
  const uint64_t gen2 = cache.MarkWatchedPagesLocked(addr_a, dwords_a * 4u);
  REQUIRE(gen2 > gen0);
  REQUIRE(cache.StoreLocked(0, addr_a, dwords_a, gen2, &dummy_vs_a));
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == &dummy_vs_a);

  cache.InvalidateAllLocked();
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == nullptr);

  // Out-of-bounds and zero-length ranges return 0 generation safely.
  REQUIRE(cache.MarkWatchedPagesLocked(kBufferSize, 64u) == 0);
  REQUIRE(cache.MarkWatchedPagesLocked(0, 0) == 0);

  cache.Shutdown();
  REQUIRE_FALSE(cache.initialized());
  REQUIRE(cache.Lookup(0, addr_a, dwords_a) == nullptr);
}

REX_TEST_CASE("PageSubmissionMarkTracker matches scalar reference across random ranges",
              "[gpu][metal_w4][page_mark]") {
  constexpr size_t kPageCount = 2048;  // 32 x 64-page words
  PageSubmissionMarkTracker tracker;
  tracker.Initialize(kPageCount);

  std::vector<uint64_t> actual(kPageCount, 0);
  std::vector<uint64_t> expected(kPageCount, 0);

  auto apply_both = [&](uint32_t first, uint32_t last, uint64_t submission) {
    tracker.MarkPages(first, last, submission, actual.data());
    if (first <= last && submission) {
      for (uint32_t page_idx = first; page_idx <= last; ++page_idx) {
        expected[page_idx] = std::max(expected[page_idx], submission);
      }
    }
    REQUIRE(actual == expected);
  };

  // Targeted boundary cases: single page, exact 64-page word edges, multi-word,
  // repeated overlapping sub-ranges, advancing submission, and older submission.
  apply_both(0, 0, 1);
  apply_both(63, 63, 1);
  apply_both(63, 64, 1);
  apply_both(0, 127, 1);
  apply_both(10, 100, 1);   // fully covered hit
  apply_both(60, 195, 1);   // partially overlapping multi-word
  apply_both(60, 195, 1);   // exact repeat hit
  apply_both(kPageCount - 1, kPageCount - 1, 1);
  apply_both(kPageCount - 70, kPageCount - 1, 2);  // submission advance
  apply_both(0, 200, 1);    // out-of-order older submission (< current)
  apply_both(128, 300, 2);  // back to current submission

  // Reset (ClearCache simulation) keeps existing array intact for higher marks.
  tracker.Reset();
  apply_both(0, 63, 3);

  // Deterministic randomized stress test (2,000 operations).
  std::mt19937 rng(0xBA028004u);
  uint64_t sub = 4;
  for (int op = 0; op < 2000; ++op) {
    const uint32_t kind = rng() % 100;
    if (kind < 5) {
      ++sub;
    } else if (kind == 5) {
      tracker.Reset();
    }
    const uint32_t start = rng() % kPageCount;
    const uint32_t span_choice = rng() % 10;
    uint32_t span = 0;
    if (span_choice < 3) {
      span = 0;  // single page
    } else if (span_choice < 7) {
      span = 1 + (rng() % 32);  // small/medium
    } else {
      span = 33 + (rng() % 256);  // multi-word
    }
    const uint32_t last =
        std::min<uint32_t>(start + span, uint32_t(kPageCount - 1));
    const uint64_t op_sub = (kind == 6 && sub > 1) ? (sub - 1) : sub;
    apply_both(start, last, op_sub);
  }
}
