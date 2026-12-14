/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#ifndef XENIA_GPU_SHARED_MEMORY_H_
#define XENIA_GPU_SHARED_MEMORY_H_

#include <atomic>
#include <utility>
#include <vector>

#include "rex/memory.h"

namespace rex {
namespace gpu::v10 {

// Manages memory for unconverted textures, resolve targets, vertex and index
// buffers that can be accessed from shaders with Xenon physical addresses, with
// system page size granularity.
class SharedMemory {
 public:
  static constexpr uint32_t kBufferSizeLog2 = 29;
  static constexpr uint32_t kBufferSize = 1 << kBufferSizeLog2;

  virtual ~SharedMemory();
  // Call in the implementation-specific ClearCache.
  virtual void ClearCache();
  virtual void SetSystemPageBlocksValidWithGpuDataWritten();

  void InvalidateAllPages();

  typedef void (*GlobalWatchCallback)(
      const global_unique_lock_type& global_lock, void* context,
      uint32_t address_first, uint32_t address_last, bool invalidated_by_gpu);
  typedef void* GlobalWatchHandle;
  // Registers a callback invoked when something is invalidated in the GPU
  // memory copy by the CPU or (if triggered explicitly - such as by a resolve)
  // by the GPU. It will be fired for writes to pages previously requested, but
  // may also be fired regardless of whether it was used by GPU emulation - for
  // example, if the game changes protection level of a memory range containing
  // the watched range.
  //
  // The callback is called within the global critical region.
  GlobalWatchHandle RegisterGlobalWatch(GlobalWatchCallback callback,
                                        void* callback_context);
  void UnregisterGlobalWatch(GlobalWatchHandle handle);
  typedef void (*WatchCallback)(const global_unique_lock_type& global_lock,
                                void* context, void* data, uint64_t argument,
                                bool invalidated_by_gpu);
  typedef void* WatchHandle;
  // Registers a callback invoked when the specified memory range is invalidated
  // in the GPU memory copy by the CPU or (if triggered explicitly - such as by
  // a resolve) by the GPU. It will be fired for writes to pages previously
  // requested, but may also be fired regardless of whether it was used by GPU
  // emulation - for example, if the game changes protection level of a memory
  // range containing the watched range.
  //
  // Generally the context is the subsystem pointer (for example, the texture
  // cache), the data is the object (such as a texture), and the argument is
  // additional subsystem/object-specific data (such as whether the range
  // belongs to the base mip level or to the rest of the mips).
  //
  // Called with the global critical region locked. Do NOT watch or unwatch
  // ranges from within it! The watch for the callback is cancelled after the
  // callback - the handle becomes invalid.
  WatchHandle WatchMemoryRange(uint32_t start, uint32_t length,
                               WatchCallback callback, void* callback_context,
                               void* callback_data, uint64_t callback_argument);
  // Unregisters previously registered watched memory range.
  void UnwatchMemoryRange(WatchHandle handle);

  // Checks if the range has been updated, uploads new data if needed and
  // ensures the host GPU memory backing the range are resident. Returns true if
  // the range has been fully updated and is usable.
  struct Range {
    uint32_t start;
    uint32_t length;
  };
  struct RequestRangeStats {
    uint32_t input_ranges = 0;
    uint32_t invalid_input_ranges = 0;
    uint32_t upload_page_ranges_before_coalesce = 0;
    uint32_t upload_page_ranges_after_coalesce = 0;
    uint64_t upload_bytes = 0;
  };
  bool RequestRange(uint32_t start, uint32_t length);
  bool RequestRanges(const Range* ranges, uint32_t range_count,
                     RequestRangeStats* stats = nullptr);
  // Non-mutating residency check for paths that must not open transfer
  // encoders. Returns true only if RequestRange would fast-path without upload.
  bool IsRangeValid(uint32_t start, uint32_t length) const;
  // Acquires a single snapshot of the active valid-page bitset so callers
  // validating multiple ranges in one draw pay only one acquire load.
  uint64_t* LoadActiveValidFlagsSnapshot() const {
    return active_valid_flags_.load(std::memory_order_acquire);
  }
  bool IsRangeValidSnapshot(uint64_t* valid_flags, uint32_t start,
                            uint32_t length) const {
    if (!length) {
      return true;
    }
    if (!valid_flags || start > kBufferSize || (kBufferSize - start) < length) {
      return false;
    }
    const uint32_t page_first = start >> page_size_log2_;
    const uint32_t page_last = (start + length - 1) >> page_size_log2_;
    const uint32_t block_first = page_first >> 6;
    const uint32_t block_last = page_last >> 6;
    uint64_t first_mask = ~((uint64_t(1) << (page_first & 63)) - 1);
    if (block_first == block_last) [[likely]] {
      if ((page_last & 63) != 63) {
        first_mask &= (uint64_t(1) << ((page_last & 63) + 1)) - 1;
      }
      const uint64_t bits =
          std::atomic_ref<uint64_t>(valid_flags[block_first])
              .load(std::memory_order_relaxed);
      return (bits & first_mask) == first_mask;
    }
    if ((std::atomic_ref<uint64_t>(valid_flags[block_first])
             .load(std::memory_order_relaxed) &
         first_mask) != first_mask) {
      return false;
    }
    for (uint32_t i = block_first + 1; i < block_last; ++i) {
      if (std::atomic_ref<uint64_t>(valid_flags[i])
              .load(std::memory_order_relaxed) != UINT64_MAX) {
        return false;
      }
    }
    const uint64_t last_mask =
        (page_last & 63) == 63
            ? UINT64_MAX
            : ((uint64_t(1) << ((page_last & 63) + 1)) - 1);
    return (std::atomic_ref<uint64_t>(valid_flags[block_last])
                .load(std::memory_order_relaxed) &
            last_mask) == last_mask;
  }
  // Non-mutating check for CPU-backed upload paths. Returns true only if no
  // page in the range is currently valid in the host GPU shared-memory copy.
  bool IsRangeInvalid(uint32_t start, uint32_t length) const;
  // Enables CPU write invalidation callbacks for a range without changing
  // shared-memory residency. Used by paths that upload directly from CPU memory
  // to a derived resource rather than to the shared-memory buffer.
  void WatchRangeForCpuWrites(uint32_t start, uint32_t length);
  bool HasMemoryInvalidationCallback() const {
    return memory_invalidation_callback_handle_ != nullptr;
  }
  uint32_t GetPageSizeLog2() const { return page_size_log2_; }
  global_unique_lock_type AcquireGlobalLock() {
    return global_critical_region_.Acquire();
  }
  uint64_t GetInvalidationEpoch() const {
    return invalidation_epoch_.load(std::memory_order_relaxed);
  }

  void TryFindUploadRange(const uint32_t& block_first,
                          const uint32_t& block_last,
                          const uint32_t& page_first, const uint32_t& page_last,
                          uint32_t& range_start,
                          unsigned int& current_upload_range,
                          std::pair<uint32_t, uint32_t>* uploads);

  void TryGetNextUploadRange(uint32_t& range_start, uint64_t& block_valid,
                             const uint32_t& i,
                             unsigned int& current_upload_range,
                             std::pair<uint32_t, uint32_t>* uploads);

  // Marks the range and, if not exact_range, potentially its surroundings
  // (to up to the first GPU-written page, as an access violation exception
  // count optimization) as modified by the CPU, also invalidating GPU-written
  // pages directly in the range.
  std::pair<uint32_t, uint32_t> MemoryInvalidationCallback(
      uint32_t physical_address_start, uint32_t length, bool exact_range);

  // Marks the range as containing GPU-generated data (such as resolves),
  // triggering modification callbacks, making it valid (so pages are not
  // copied from the main memory until they're modified by the CPU) and
  // protecting it. Before writing anything from the GPU side, RequestRange must
  // be called, to make sure, if the GPU writes don't overwrite *everything* in
  // the pages they touch, the CPU data is properly loaded to the unmodified
  // regions in those pages.
  void RangeWrittenByGpu(uint32_t start, uint32_t length);

  // Physical ranges (address, length) whose current data only the GPU copy holds, for a save point.
  std::vector<std::pair<uint32_t, uint32_t>> GpuWrittenRanges();

 protected:
  SharedMemory(rex::memory::Memory& memory);
  // Call in implementation-specific initialization.
  bool InitializeCommon();
  void InitializeSparseHostGpuMemory(uint32_t granularity_log2);
  // Call last in implementation-specific shutdown, also callable from the
  // destructor.
  void ShutdownCommon();

  // Sparse allocations are 4 MB, so not too many of them are allocated, but
  // also not to waste too much memory for padding (with 16 MB there's too
  // much).
  static constexpr uint32_t kHostGpuMemoryOptimalSparseAllocationLog2 = 22;
  static_assert(kHostGpuMemoryOptimalSparseAllocationLog2 <= kBufferSizeLog2);

  rex::memory::Memory& memory() const { return memory_; }

  uint32_t page_size_log2() const { return page_size_log2_; }

  uint32_t host_gpu_memory_sparse_granularity_log2() const {
    return host_gpu_memory_sparse_granularity_log2_;
  }

  // Allocations in the host buffer are aligned the same way as in the guest
  // physical memory (for instance, if an allocation is 64 KB, it can represent
  // 0-64 KB, 64-128 KB, 128-192 KB in the guest memory, and so on, but not
  // something like 16-80 KB. This is assumed by the rules for texture data
  // access in the texture cache.
  virtual bool AllocateSparseHostGpuMemoryRange(uint32_t offset_allocations,
                                                uint32_t length_allocations);

  // Mark the memory range as updated and protect it.
  void MakeRangeValid(uint32_t start, uint32_t length, bool written_by_gpu);

  // Uploads a range of host pages - only called if host GPU sparse memory
  // allocation succeeded if needed. While uploading, MakeRangeValid must be
  // called for each successfully uploaded range as early as possible, before
  // the memcpy, to make sure invalidation that happened during the CPU -> GPU
  // memcpy isn't missed (upload_page_ranges is in pages because of this -
  // MakeRangeValid has page granularity). upload_page_ranges are sorted in
  // ascending address order, so front and back can be used to determine the
  // overall bounds of pages to be uploaded.
  virtual bool UploadRanges(
      const std::pair<uint32_t, uint32_t>* upload_page_ranges,
      uint32_t num_upload_ranges) = 0;

  const std::vector<std::pair<uint32_t, uint32_t>>& trace_download_ranges() {
    return trace_download_ranges_;
  }
  uint32_t trace_download_page_count() const {
    return trace_download_page_count_;
  }
  // Fills trace_download_ranges() and trace_download_page_count() with
  // GPU-written ranges that need to be downloaded, and also invalidates
  // non-GPU-written ranges so only the needed data - not the all the collected
  // data - will be written in the trace. trace_download_page_count() will be 0
  // if nothing to download.
  void PrepareForTraceDownload();
  // Release memory used for trace download ranges, to be called after
  // downloading or in cases when download is dropped.
  void ReleaseTraceDownloadRanges();

  // Called at the end of every successful RequestRanges with the merged (start, length) byte
  // ranges, after any uploads for them were recorded.
  virtual void OnRangesRequested(const std::vector<std::pair<uint32_t, uint32_t>>& ranges) {
    (void)ranges;
  }

  uint64_t* active_valid_flags_acquire() const {
    return active_valid_flags_.load(std::memory_order_acquire);
  }

 private:
  rex::memory::Memory& memory_;

  // Log2 of invalidation granularity (the system page size, but the dependency
  // on it is not hard - the access callback takes a range as an argument, and
  // touched pages of the buffer of this size will be invalidated).
  uint32_t page_size_log2_;

  bool EnsureHostGpuMemoryAllocated(uint32_t start, uint32_t length);
  // Returns true when every page of the in-bounds non-empty range is valid,
  // without taking the global lock. Runs on the GPU thread only.
  bool AreAllPagesValidUnlocked(uint32_t start, uint32_t length) const;
  uint32_t host_gpu_memory_sparse_granularity_log2_ = UINT32_MAX;
  std::vector<uint64_t> host_gpu_memory_sparse_allocated_;
  uint32_t host_gpu_memory_sparse_allocations_ = 0;
  uint32_t host_gpu_memory_sparse_used_bytes_ = 0;

  void* memory_invalidation_callback_handle_ = nullptr;
  void* memory_data_provider_handle_ = nullptr;
  static constexpr unsigned int MAX_UPLOAD_RANGES = 65536;

  // Ranges that need to be uploaded, generated by GetRangesToUpload (a
  // persistently allocated vector).
  // std::vector<std::pair<uint32_t, uint32_t>> upload_ranges_;
  FixedVMemVector<MAX_UPLOAD_RANGES * sizeof(std::pair<uint32_t, uint32_t>)>
      upload_ranges_;

  // Mutex between the guest memory subsystem and the command processor, to be
  // locked when checking or updating validity of pages/ranges and when firing
  // watches.
  static constexpr rex::global_critical_region global_critical_region_{};

  // ***************************************************************************
  // Things below should be fully protected by global_critical_region.
  // ***************************************************************************

  struct SystemPageFlagsBlock {
    // Whether each page is up to date in the GPU buffer.
    uint64_t valid;
    // Subset of valid pages - whether each page in the GPU buffer contains data
    // that was written on the GPU, thus should not be invalidated spuriously.
    uint64_t valid_and_gpu_written;
  };

  // chrispy: todo, systempageflagsblock should be 3 different arrays
  //  Flags for each 64 system pages, interleaved as blocks, so bit scan can be
  //  used to quickly extract ranges.
  // std::vector<SystemPageFlagsBlock> system_page_flags_;

  // Double-buffered valid flags for lock-free reads during frame-end clears.
  // Writers still use the lock for read-modify-write operations, but readers
  // can access the active buffer without blocking.
  uint64_t* valid_buffer_a_ = nullptr;
  uint64_t* valid_buffer_b_ = nullptr;
  std::atomic<uint64_t*> active_valid_flags_{nullptr};
  std::atomic<uint64_t*> staging_valid_flags_{nullptr};

  // Dirty flag to track if GPU-written data has changed since last copy.
  // Avoids unnecessary 16KB copies when no GPU writes occurred.
  std::atomic<bool> gpu_written_data_dirty_{false};

  // Dirty blocks bitmap for partial copying optimization.
  // Each bit tracks a 64-entry chunk (512 bytes) of the 2048-entry array.
  // Total: 32 chunks requiring 32 bits. When GPU writes are localized,
  // this reduces copy overhead by 80-95%.
  std::atomic<uint32_t> dirty_blocks_{0};
  std::atomic<uint64_t> invalidation_epoch_{0};

  uint64_t* system_page_flags_valid_and_gpu_written_ = nullptr;
  unsigned num_system_page_flags_ = 0;
  static std::pair<uint32_t, uint32_t> MemoryInvalidationCallbackThunk(
      void* context_ptr, uint32_t physical_address_start, uint32_t length,
      bool exact_range);

  struct GlobalWatch {
    GlobalWatchCallback callback;
    void* callback_context;
  };
  std::vector<GlobalWatch*> global_watches_;
  struct WatchNode;
  // Watched range placed by other GPU subsystems.
  struct WatchRange {
    union {
      struct {
        WatchCallback callback;
        void* callback_context;
        void* callback_data;
        uint64_t callback_argument;
        WatchNode* node_first;
        uint32_t page_first;
        uint32_t page_last;
      };
      WatchRange* next_free;
    };
    // [watch-guard] set while linked; a second unlink of the same range
    // (double free) corrupts the free list, so it is caught here instead.
    bool linked;
  };
  // Node for faster checking of watches when pages have been written to - all
  // 512 MB are split into smaller equally sized buckets, and then ranges are
  // linearly checked.
  struct WatchNode {
    union {
      struct {
        WatchRange* range;
        // Link to another node of this watched range in the next bucket.
        WatchNode* range_node_next;
        // Links to nodes belonging to other watched ranges in the bucket.
        WatchNode* bucket_node_previous;
        WatchNode* bucket_node_next;
      };
      WatchNode* next_free;
    };
  };
  static constexpr uint32_t kWatchBucketSizeLog2 = 22;
  static constexpr uint32_t kWatchBucketCount =
      1 << (kBufferSizeLog2 - kWatchBucketSizeLog2);
  WatchNode* watch_buckets_[kWatchBucketCount] = {};
  // Allocation from pools - taking new WatchRanges and WatchNodes from the free
  // list, and if there are none, creating a pool if the current one is fully
  // used, and linearly allocating from the current pool.
  static constexpr uint32_t kWatchRangePoolSize = 8192;
  static constexpr uint32_t kWatchNodePoolSize = 8192;
  std::vector<WatchRange*> watch_range_pools_;
  std::vector<WatchNode*> watch_node_pools_;
  uint32_t watch_range_current_pool_allocated_ = 0;
  uint32_t watch_node_current_pool_allocated_ = 0;
  WatchRange* watch_range_first_free_ = nullptr;
  WatchNode* watch_node_first_free_ = nullptr;

  // GPU-written memory downloading for traces. <Start address, length>.
  std::vector<std::pair<uint32_t, uint32_t>> trace_download_ranges_;
  uint32_t trace_download_page_count_ = 0;

  // Triggers the watches (global and per-range), removing triggered range
  // watches.
  void FireWatches(uint32_t page_first, uint32_t page_last,
                   bool invalidated_by_gpu);
  // Unlinks and frees the range and its nodes. Call this in the global critical
  // region.
  void UnlinkWatchRange(WatchRange* range);
};

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_SHARED_MEMORY_H_
