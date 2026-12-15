// SPDX-License-Identifier: 0BSD

#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace rex::graphics::metal {

// Widens [first, last] to cover pages of a 64-page flag block that `valid_bits`
// sets and `old_bits` did not. Pages already valid are already write-watched, so
// MakeRangeValid only has to arm the span of pages that just became valid.
// first == UINT32_MAX means no page is new yet (last then starts at 0).
inline void AccumulateNewlyValidPages(uint32_t block, uint64_t valid_bits,
                                      uint64_t old_bits, uint32_t& first,
                                      uint32_t& last) {
  const uint64_t added = valid_bits & ~old_bits;
  if (!added) {
    return;
  }
  first = std::min(first, (block << 6) + uint32_t(std::countr_zero(added)));
  last = std::max(last, (block << 6) + 63 - uint32_t(std::countl_zero(added)));
}

// Transitively expands [start, end) to cover any watched ranges that overlap it
// (directly or via a chain of overlapping resolves), so overlapping resolves are
// awaited and copied in chronological order (xenia-canary 47c5fe5dc7).
// Range must expose .start and .end (uint32_t, half-open [start, end)).
template <typename Range>
std::pair<uint32_t, uint32_t> ExpandOverlappingReadWatchSpan(
    const std::vector<Range>& ranges, uint32_t start, uint32_t end) {
  if (start >= end || ranges.empty()) {
    return {start, end};
  }
  uint32_t range_start = start;
  uint32_t range_end = end;
  bool grown = true;
  while (grown) {
    grown = false;
    for (const Range& r : ranges) {
      if (r.end <= range_start || r.start >= range_end) {
        continue;
      }
      if (r.start < range_start) {
        range_start = r.start;
        grown = true;
      }
      if (r.end > range_end) {
        range_end = r.end;
        grown = true;
      }
    }
  }
  return {range_start, range_end};
}

// Retires ranges matching predicate(r) in chronological order, calling
// on_retire(r) for each retired range and compacting the remaining ranges in
// place without reordering them.
template <typename Range, typename Predicate, typename OnRetire>
void RetireOrderedReadWatchRanges(std::vector<Range>& ranges,
                                  Predicate&& should_retire,
                                  OnRetire&& on_retire) {
  size_t kept = 0;
  for (size_t i = 0; i < ranges.size(); ++i) {
    if (should_retire(ranges[i])) {
      on_retire(ranges[i]);
    } else {
      if (kept != i) {
        ranges[kept] = ranges[i];
      }
      ++kept;
    }
  }
  ranges.resize(kept);
}

// Merges a completed memexport readback into guest memory one dword at a
// time when the CPU also wrote the range after the export. The CPU's data wins
// only where it changed (guest != guest_snapshot), so a GPU flag exported into
// a structure the CPU keeps updating (MW2012's job-system signal slots) is not
// lost. Dwords still equal to the pre-draw GPU copy (gpu_snapshot, may be
// null) were not exported and may hold stale data, so they are never copied.
// on_copy(d, old_value, new_value) runs for every dword written. Returns the
// number of CPU-written dwords kept.
template <typename OnCopy>
uint32_t MergeMemexportReadback(uint32_t* guest, const uint32_t* gpu,
                                const uint32_t* guest_snapshot,
                                const uint32_t* gpu_snapshot, size_t count,
                                OnCopy&& on_copy) {
  uint32_t cpu_kept = 0;
  for (size_t d = 0; d < count; ++d) {
    const uint32_t old_value = guest[d];
    if (old_value != guest_snapshot[d]) {
      ++cpu_kept;
      continue;
    }
    if (gpu[d] == old_value) continue;
    if (gpu_snapshot && gpu[d] == gpu_snapshot[d]) continue;
    guest[d] = gpu[d];
    on_copy(d, old_value, gpu[d]);
  }
  return cpu_kept;
}

}  // namespace rex::graphics::metal
