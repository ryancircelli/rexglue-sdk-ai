// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

#ifndef XENIA_GPU_METAL_METAL_SHADER_ADDR_CACHE_H_
#define XENIA_GPU_METAL_METAL_SHADER_ADDR_CACHE_H_

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rex::gpu::v10::metal {

// Write-watched physical-address cache for PM4_IM_LOAD shader microcode.
//
// Threading protocol:
// - Lookup() runs lock-free on the GPU Commands thread after verifying no
//   deferred CPU write-watch invalidation is pending.
// - MarkWatchedPages(), Store(), OnRangeInvalidated(), and InvalidateAll()
//   run under SharedMemory's global critical region so watched_pages_ and
//   generation_ updates are strictly serialized.
class PhysicalShaderCache {
 public:
  static constexpr uint32_t kSetCount = 512;
  static constexpr uint32_t kWays = 2;

  struct Entry {
    uint32_t phys_address = 0;
    uint32_t dword_count = 0;
    uint32_t shader_type = 0;
    uint64_t generation = 0;
    void* shader = nullptr;
  };

  void Initialize(uint32_t buffer_size, uint32_t page_size_log2) {
    buffer_size_ = buffer_size;
    page_size_log2_ = page_size_log2;
    const uint32_t num_pages = buffer_size_ >> page_size_log2_;
    const size_t num_words = (size_t(num_pages) + 63u) >> 6;
    watched_pages_.assign(num_words, 0);
    watched_word_first_ = num_words;
    watched_word_last_ = 0;
    sets_.fill({});
    set_victim_.fill(0);
    generation_.store(1, std::memory_order_release);
  }

  void Shutdown() {
    watched_pages_.clear();
    watched_word_first_ = 0;
    watched_word_last_ = 0;
    sets_.fill({});
    set_victim_.fill(0);
    generation_.store(0, std::memory_order_release);
  }

  bool initialized() const { return !watched_pages_.empty(); }

  uint64_t CurrentGeneration() const {
    return generation_.load(std::memory_order_acquire);
  }

  // Lock-free lookup (GPU Commands thread only).
  void* Lookup(uint32_t shader_type, uint32_t phys_address,
               uint32_t dword_count) const {
    const uint64_t gen = generation_.load(std::memory_order_acquire);
    if (!gen) {
      return nullptr;
    }
    const uint32_t set_idx = ComputeSetIndex(shader_type, phys_address, dword_count);
    const auto& ways = sets_[set_idx];
    for (uint32_t w = 0; w < kWays; ++w) {
      const Entry& e = ways[w];
      if (e.generation == gen && e.phys_address == phys_address &&
          e.dword_count == dword_count && e.shader_type == shader_type) {
        return e.shader;
      }
    }
    return nullptr;
  }

  // Caller holds SharedMemory's global critical region. Marks the host pages
  // covering [phys_address, phys_address + byte_length) as watched and returns
  // the current generation to stamp into Store().
  uint64_t MarkWatchedPagesLocked(uint32_t phys_address, uint32_t byte_length) {
    if (!byte_length || phys_address >= buffer_size_ || watched_pages_.empty()) {
      return 0;
    }
    const uint32_t clamped_len =
        (buffer_size_ - phys_address) < byte_length
            ? (buffer_size_ - phys_address)
            : byte_length;
    const uint32_t page_first = phys_address >> page_size_log2_;
    const uint32_t page_last =
        (phys_address + clamped_len - 1u) >> page_size_log2_;
    const uint32_t word_first = page_first >> 6;
    const uint32_t word_last = page_last >> 6;
    if (word_last >= watched_pages_.size()) {
      return 0;
    }
    for (uint32_t w = word_first; w <= word_last; ++w) {
      uint64_t mask = UINT64_MAX;
      if (w == word_first) {
        mask &= ~((uint64_t(1) << (page_first & 63u)) - 1u);
      }
      if (w == word_last && (page_last & 63u) != 63u) {
        mask &= (uint64_t(1) << ((page_last & 63u) + 1u)) - 1u;
      }
      watched_pages_[w] |= mask;
    }
    if (word_first < watched_word_first_) {
      watched_word_first_ = word_first;
    }
    if (word_last > watched_word_last_) {
      watched_word_last_ = word_last;
    }
    return generation_.load(std::memory_order_relaxed);
  }

  // Caller holds SharedMemory's global critical region (or GPU Commands thread
  // after verifying generation matches). Only stores if generation is still
  // active (no invalidation happened while hashing).
  bool StoreLocked(uint32_t shader_type, uint32_t phys_address,
                   uint32_t dword_count, uint64_t expected_generation,
                   void* shader) {
    if (!shader || !expected_generation ||
        generation_.load(std::memory_order_relaxed) != expected_generation) {
      return false;
    }
    const uint32_t set_idx = ComputeSetIndex(shader_type, phys_address, dword_count);
    auto& ways = sets_[set_idx];
    // Prefer overwriting an existing matching entry or a stale/empty slot.
    uint32_t slot = set_victim_[set_idx] & (kWays - 1u);
    for (uint32_t w = 0; w < kWays; ++w) {
      if (ways[w].generation != expected_generation ||
          (ways[w].phys_address == phys_address &&
           ways[w].dword_count == dword_count &&
           ways[w].shader_type == shader_type)) {
        slot = w;
        break;
      }
    }
    ways[slot] = {phys_address, dword_count, shader_type, expected_generation,
                  shader};
    set_victim_[set_idx] = uint8_t((slot + 1u) & (kWays - 1u));
    return true;
  }

  // Caller holds SharedMemory's global critical region. Called from SharedMemory
  // global watch when [address_first, address_last] (inclusive) is invalidated.
  // Returns true if any watched shader page overlapped and the cache was
  // invalidated.
  bool OnRangeInvalidatedLocked(uint32_t address_first, uint32_t address_last) {
    if (watched_word_first_ >= watched_pages_.size() ||
        address_first > address_last || address_first >= buffer_size_) {
      return false;
    }
    if (address_last >= buffer_size_) {
      address_last = buffer_size_ - 1u;
    }
    const uint32_t page_first = address_first >> page_size_log2_;
    const uint32_t page_last = address_last >> page_size_log2_;
    const uint32_t word_first = page_first >> 6;
    const uint32_t word_last = page_last >> 6;
    if (word_last < watched_word_first_ || word_first > watched_word_last_) {
      return false;
    }
    const uint32_t scan_first =
        word_first > watched_word_first_ ? word_first : uint32_t(watched_word_first_);
    const uint32_t scan_last =
        word_last < watched_word_last_ ? word_last : uint32_t(watched_word_last_);
    bool hit = false;
    for (uint32_t w = scan_first; w <= scan_last; ++w) {
      uint64_t mask = UINT64_MAX;
      if (w == word_first) {
        mask &= ~((uint64_t(1) << (page_first & 63u)) - 1u);
      }
      if (w == word_last && (page_last & 63u) != 63u) {
        mask &= (uint64_t(1) << ((page_last & 63u) + 1u)) - 1u;
      }
      if ((watched_pages_[w] & mask) != 0) {
        hit = true;
        break;
      }
    }
    if (!hit) {
      return false;
    }
    InvalidateAllLocked();
    return true;
  }

  // Caller holds SharedMemory's global critical region.
  void InvalidateAllLocked() {
    if (watched_word_first_ <= watched_word_last_ &&
        watched_word_last_ < watched_pages_.size()) {
      std::memset(watched_pages_.data() + watched_word_first_, 0,
                  (watched_word_last_ - watched_word_first_ + 1u) *
                      sizeof(uint64_t));
    }
    watched_word_first_ = watched_pages_.size();
    watched_word_last_ = 0;
    uint64_t next = generation_.load(std::memory_order_relaxed) + 1u;
    if (next == 0) {
      // Generation wrapped (impossible in practice, handle cleanly).
      sets_.fill({});
      next = 1;
    }
    generation_.store(next, std::memory_order_release);
  }

 private:
  static uint32_t ComputeSetIndex(uint32_t shader_type, uint32_t phys_address,
                                  uint32_t dword_count) {
    uint64_t h = (uint64_t(phys_address >> 2) * UINT64_C(0x9E3779B97F4A7C15)) ^
                 (uint64_t(dword_count) * UINT64_C(0xBF58476D1CE4E5B9)) ^
                 (uint64_t(shader_type) * UINT64_C(0x94D049BB133111EB));
    return uint32_t((h ^ (h >> 32)) & (kSetCount - 1u));
  }

  uint32_t buffer_size_ = 0;
  uint32_t page_size_log2_ = 12;
  std::vector<uint64_t> watched_pages_;
  size_t watched_word_first_ = 0;
  size_t watched_word_last_ = 0;
  std::atomic<uint64_t> generation_{0};
  std::array<std::array<Entry, kWays>, kSetCount> sets_{};
  std::array<uint8_t, kSetCount> set_victim_{};
};

}  // namespace rex::gpu::v10::metal

#endif  // XENIA_GPU_METAL_METAL_SHADER_ADDR_CACHE_H_
