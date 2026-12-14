// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

#ifndef XENIA_GPU_METAL_METAL_PAGE_MARK_TRACKER_H_
#define XENIA_GPU_METAL_METAL_PAGE_MARK_TRACKER_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rex::gpu::v10::metal {

// L1-resident 1-bit-per-page tracker for MetalSharedMemory::MarkGpuAccess.
//
// In a single GPU submission, hundreds of draws touch overlapping page ranges
// of large shared vertex/index buffers. Tracking which pages have already been
// marked for `current_submission_` in a compact bitset (4 KB for 512 MB / 16 KB
// pages) skips reads/writes to the 256 KB per-page submission array for all
// already-marked pages while preserving exact max-submission semantics.
class PageSubmissionMarkTracker {
 public:
  void Initialize(size_t page_count) {
    const size_t word_count = (page_count + 63u) >> 6;
    marked_bits_.assign(word_count, 0);
    dirty_word_first_ = word_count;
    dirty_word_last_ = 0;
    current_submission_ = 0;
  }

  void Reset() {
    ClearDirtyWords();
    current_submission_ = 0;
  }

  void MarkPages(uint32_t page_first, uint32_t page_last,
                 uint64_t submission_index, uint64_t* pages) {
    if (page_first > page_last || !submission_index) {
      return;
    }
    if (marked_bits_.empty()) {
      MarkPagesUncheckedLoop(page_first, page_last, submission_index, pages);
      return;
    }
    if (submission_index > current_submission_) {
      ClearDirtyWords();
      current_submission_ = submission_index;
    } else if (submission_index < current_submission_) {
      // Preserve exact max semantics if ever called with an older submission.
      MarkPagesUncheckedLoop(page_first, page_last, submission_index, pages);
      return;
    }

    const uint32_t word_first = page_first >> 6;
    const uint32_t word_last = page_last >> 6;
    uint64_t* bits = marked_bits_.data();

    uint64_t first_mask = ~((uint64_t(1) << (page_first & 63u)) - 1u);
    if (word_first == word_last) {
      if ((page_last & 63u) != 63u) {
        first_mask &= (uint64_t(1) << ((page_last & 63u) + 1u)) - 1u;
      }
      const uint64_t missing = (~bits[word_first]) & first_mask;
      if (!missing) {
        return;
      }
      bits[word_first] |= missing;
      NoteDirtyWord(word_first);
      UpdateMissingPages(word_first, missing, submission_index, pages);
      return;
    }

    // First partial/full word.
    {
      const uint64_t missing = (~bits[word_first]) & first_mask;
      if (missing) {
        bits[word_first] |= missing;
        NoteDirtyWord(word_first);
        UpdateMissingPages(word_first, missing, submission_index, pages);
      }
    }
    // Middle full 64-page words.
    for (uint32_t w = word_first + 1u; w < word_last; ++w) {
      const uint64_t missing = ~bits[w];
      if (!missing) {
        continue;
      }
      bits[w] = UINT64_MAX;
      NoteDirtyWord(w);
      if (missing == UINT64_MAX) {
        uint64_t* dst = pages + (size_t(w) << 6);
        for (uint32_t b = 0; b < 64u; ++b) {
          if (dst[b] < submission_index) {
            dst[b] = submission_index;
          }
        }
      } else {
        UpdateMissingPages(w, missing, submission_index, pages);
      }
    }
    // Last partial/full word.
    {
      const uint64_t last_mask =
          (page_last & 63u) == 63u
              ? UINT64_MAX
              : ((uint64_t(1) << ((page_last & 63u) + 1u)) - 1u);
      const uint64_t missing = (~bits[word_last]) & last_mask;
      if (missing) {
        bits[word_last] |= missing;
        NoteDirtyWord(word_last);
        UpdateMissingPages(word_last, missing, submission_index, pages);
      }
    }
  }

 private:
  static void MarkPagesUncheckedLoop(uint32_t page_first, uint32_t page_last,
                                     uint64_t submission_index,
                                     uint64_t* pages) {
    for (uint32_t page = page_first; page <= page_last; ++page) {
      if (pages[page] < submission_index) {
        pages[page] = submission_index;
      }
    }
  }

  static void UpdateMissingPages(uint32_t word_index, uint64_t missing,
                                 uint64_t submission_index, uint64_t* pages) {
    uint64_t* base = pages + (size_t(word_index) << 6);
    while (missing) {
      const uint32_t bit = uint32_t(__builtin_ctzll(missing));
      missing &= missing - 1u;
      if (base[bit] < submission_index) {
        base[bit] = submission_index;
      }
    }
  }

  void NoteDirtyWord(size_t word_index) {
    if (word_index < dirty_word_first_) {
      dirty_word_first_ = word_index;
    }
    if (word_index > dirty_word_last_) {
      dirty_word_last_ = word_index;
    }
  }

  void ClearDirtyWords() {
    if (dirty_word_first_ <= dirty_word_last_ &&
        dirty_word_last_ < marked_bits_.size()) {
      std::memset(marked_bits_.data() + dirty_word_first_, 0,
                  (dirty_word_last_ - dirty_word_first_ + 1u) *
                      sizeof(uint64_t));
    }
    dirty_word_first_ = marked_bits_.size();
    dirty_word_last_ = 0;
  }

  std::vector<uint64_t> marked_bits_;
  size_t dirty_word_first_ = 0;
  size_t dirty_word_last_ = 0;
  uint64_t current_submission_ = 0;
};

}  // namespace rex::gpu::v10::metal

#endif  // XENIA_GPU_METAL_METAL_PAGE_MARK_TRACKER_H_
