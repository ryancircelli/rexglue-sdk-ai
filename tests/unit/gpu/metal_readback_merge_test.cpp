// SPDX-License-Identifier: 0BSD
#include "rex/graphics/metal/metal_readback_merge.h"
#include <cstdlib>
#include <iostream>
#include <vector>
using namespace rex::graphics::metal;
#define CHECK(x) do { if (!(x)) { std::cerr << "failed line " << __LINE__ << '\n'; std::abort(); } } while (0)
int main() {
  // dword 0: CPU rewrote it after the export -> CPU wins.
  // dword 1: GPU exported a signal -> copied.
  // dword 2: GPU buffer holds stale pre-upload data it never exported -> kept.
  // dword 3: unchanged everywhere.
  std::vector<uint32_t> snap = {1, 2, 3, 4};
  std::vector<uint32_t> guest = {9, 2, 3, 4};
  std::vector<uint32_t> gpu = {5, 0x7F000012, 0xDEAD, 4};
  std::vector<uint32_t> gpu_snap = {5, 0, 0xDEAD, 4};
  std::vector<size_t> copied;
  uint32_t kept = MergeMemexportReadback(guest.data(), gpu.data(), snap.data(), gpu_snap.data(), 4,
      [&](size_t d, uint32_t old_value, uint32_t v) { CHECK(old_value == 2 && v == 0x7F000012); copied.push_back(d); });
  CHECK(kept == 1);
  CHECK((guest == std::vector<uint32_t>{9, 0x7F000012, 3, 4}));
  CHECK((copied == std::vector<size_t>{1}));
  // Without a GPU snapshot every GPU-changed dword the CPU left alone is copied.
  guest = {1, 2, 3, 4};
  kept = MergeMemexportReadback(guest.data(), gpu.data(), snap.data(), nullptr, 4, [](size_t, uint32_t, uint32_t) {});
  CHECK(kept == 0);
  CHECK((guest == std::vector<uint32_t>{5, 0x7F000012, 0xDEAD, 4}));
  // The CPU wrote nothing since the export (this used to be a whole-range copy):
  // the exported dword lands, the stale GPU word does not.
  guest = snap;
  kept = MergeMemexportReadback(guest.data(), gpu.data(), snap.data(), gpu_snap.data(), 4, [](size_t, uint32_t, uint32_t) {});
  CHECK(kept == 0);
  CHECK((guest == std::vector<uint32_t>{1, 0x7F000012, 3, 4}));

  // Transitive overlap expansion & chronological compaction (xenia-canary 47c5fe5dc7).
  struct FakeWatch {
    uint32_t start;
    uint32_t end;
    uint32_t id;
  };
  std::vector<FakeWatch> watches = {
      {0x1000, 0x3000, 1},  // oldest
      {0x8000, 0x9000, 2},  // disjoint
      {0x2000, 0x4000, 3},  // overlaps 1
      {0x3800, 0x5000, 4},  // overlaps 3 transitively
  };
  const auto [span_start, span_end] =
      ExpandOverlappingReadWatchSpan(watches, 0x1000, 0x2000);
  CHECK(span_start == 0x1000);
  CHECK(span_end == 0x5000);

  // Retiring disjoint entry 2 first must preserve the chronological order of 1, 3, 4.
  std::vector<uint32_t> retired_ids;
  RetireOrderedReadWatchRanges(
      watches, [](const FakeWatch& w) { return w.id == 2; },
      [&](const FakeWatch& w) { retired_ids.push_back(w.id); });
  CHECK((retired_ids == std::vector<uint32_t>{2}));
  CHECK(watches.size() == 3);
  CHECK(watches[0].id == 1 && watches[1].id == 3 && watches[2].id == 4);

  // Now retiring the overlapping chain copies oldest-to-newest (1, 3, 4).
  retired_ids.clear();
  RetireOrderedReadWatchRanges(
      watches,
      [span_start, span_end](const FakeWatch& w) {
        return w.end > span_start && w.start < span_end;
      },
      [&](const FakeWatch& w) { retired_ids.push_back(w.id); });
  CHECK((retired_ids == std::vector<uint32_t>{1, 3, 4}));
  CHECK(watches.empty());

  // Only pages that just became valid need the write watch armed again.
  {
    
    uint32_t first = UINT32_MAX, last = 0;
    // Everything in the block was already valid: nothing to arm.
    AccumulateNewlyValidPages(3, ~0ull, ~0ull, first, last);
    CHECK(first == UINT32_MAX && last == 0);
    // Pages 4..7 of block 1 are new, 0..3 were valid already.
    AccumulateNewlyValidPages(1, 0xFFull, 0x0Full, first, last);
    CHECK(first == 64 + 4 && last == 64 + 7);
    // A later block widens the span; lowest and highest bit of a block count.
    AccumulateNewlyValidPages(2, 1ull | (1ull << 63), 0, first, last);
    CHECK(first == 64 + 4 && last == 128 + 63);
    // An earlier block moves the start down; already-valid bits inside are skipped.
    AccumulateNewlyValidPages(0, 0b1010ull, 0b0010ull, first, last);
    CHECK(first == 3 && last == 128 + 63);
    // Block 0 page 0 alone is a real span, not the "none" sentinel.
    uint32_t f0 = UINT32_MAX, l0 = 0;
    AccumulateNewlyValidPages(0, 1ull, 0, f0, l0);
    CHECK(f0 == 0 && l0 == 0);
  }

  std::cout << "metal_readback_merge_tests ok\n";
}
