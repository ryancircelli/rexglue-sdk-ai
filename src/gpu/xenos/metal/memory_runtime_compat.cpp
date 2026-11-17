// SPDX-License-Identifier: BSD-3-Clause
#include <cstddef>

namespace rex::memory {
size_t GetPageSize();
size_t GetAllocationGranularity();
void Copy128Aligned(void* dest, const void* src, size_t count);
bool IsWritableExecutableMemorySupported();

// size_t page_size() { return GetPageSize(); }
// size_t allocation_granularity() { return GetAllocationGranularity(); }
void copy_128_aligned(void* dest, const void* src, size_t count) {
  Copy128Aligned(dest, src, count);
}
bool IsWritableExecutableMemoryPreferred() {
  return IsWritableExecutableMemorySupported();
}
}  // namespace rex::memory
