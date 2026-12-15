/**
 * @file        tests/unit/kernel/heap_allocation_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <future>
#include <random>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/kernel/heap.h>
#include <rex/memory/virtual_memory.h>

#include "kernel/physical_heap_observer.h"
#include "test_memory.h"

namespace {

using rex::test::GetTestMemory;

rex::kernel::BaseHeap* MutableHeap(const rex::kernel::BaseHeap* heap) {
  return const_cast<rex::kernel::BaseHeap*>(heap);
}

constexpr u32 kViewRangeSize = 0x10000;
constexpr u32 kViewReserveCommit =
    rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;
constexpr u32 kViewReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
constexpr auto kCallTimeout = std::chrono::seconds(10);
constexpr auto kHeldWindow = std::chrono::milliseconds(200);

struct CompetingCall {
  explicit CompetingCall(std::function<bool()> competing) : call(std::move(competing)) {}

  std::function<bool()> call;
  std::future<bool> done;
  u32 starts = 0;
  bool finished_in_window = false;

  void Start(std::chrono::milliseconds window) {
    if (starts++ != 0) {
      return;
    }
    done = std::async(std::launch::async, [this] { return call(); });
    finished_in_window = done.wait_for(window) == std::future_status::ready;
  }

  bool Finish() {
    REQUIRE(starts == 1);
    REQUIRE(done.wait_for(kCallTimeout) == std::future_status::ready);
    return done.get();
  }
};

std::pair<u32, u32> StartFromInvalidation(void* context, u32 physical_address_start, u32 length,
                                          bool) {
  static_cast<CompetingCall*>(context)->Start(kCallTimeout);
  return {physical_address_start, length};
}

CompetingCall* g_observed_call = nullptr;

void StartFromObserver() {
  g_observed_call->Start(kHeldWindow);
}

class ObservedCallScope {
 public:
  explicit ObservedCallScope(CompetingCall& call) {
    g_observed_call = &call;
    rex::kernel::SetPhysicalHeapObserverForTest(&StartFromObserver);
  }
  ~ObservedCallScope() {
    rex::kernel::SetPhysicalHeapObserverForTest(nullptr);
    g_observed_call = nullptr;
  }
  ObservedCallScope(const ObservedCallScope&) = delete;
  ObservedCallScope& operator=(const ObservedCallScope&) = delete;
};

rex::kernel::PhysicalHeap& WriteCombinedView() {
  auto* view = static_cast<rex::kernel::PhysicalHeap*>(GetTestMemory().LookupHeap(0xE0000000));
  REQUIRE(view != nullptr);
  return *view;
}

u32 AllocViewRange(rex::kernel::PhysicalHeap& view) {
  u32 address = 0;
  REQUIRE(view.Alloc(kViewRangeSize, rex::kernel::kPageSize4KiB, kViewReserveCommit, kViewReadWrite,
                     true, &address));
  return address;
}

rex::kernel::HeapAllocation QueryRegion(rex::kernel::BaseHeap& heap, u32 address) {
  rex::kernel::HeapAllocation info{};
  REQUIRE(heap.QueryRegionInfo(address, &info));
  return info;
}

}  // namespace

REX_TEST_CASE("Heap allocation rounds size up to page size", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  // 0x10000000 is served by the v00000000 heap with 4KB pages.
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  SECTION("Size smaller than page size rounds to page size") {
    u32 addr = 0;
    bool result = heap->Alloc(
        100, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);
    REQUIRE(addr != 0);

    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096);

    heap->Release(addr, nullptr);
  }

  SECTION("Size of 4 bytes rounds to 4096") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096);

    heap->Release(addr, nullptr);
  }

  SECTION("Size exactly page size stays unchanged") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096);

    heap->Release(addr, nullptr);
  }

  SECTION("Allocation of several pages") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096 * 4, 4096,
        rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096 * 4);

    heap->Release(addr, nullptr);
  }
}

REX_TEST_CASE("Heap allocation rounds alignment up to page size", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  SECTION("Small alignment rounds to page size") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 32, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    CHECK((addr % 4096) == 0);

    heap->Release(addr, nullptr);
  }

  SECTION("Large alignment is respected") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    CHECK((addr % 65536) == 0);

    heap->Release(addr, nullptr);
  }
}

REX_TEST_CASE("Bottom-up allocation starts after reserved first 64KB", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  // The first 64KB (0x10000) is reserved, so allocations start at 0x10000 or later.
  CHECK(addr >= 0x10000);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Top-down allocation returns high addresses", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr_bottom = 0;
  u32 addr_top = 0;

  heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr_bottom);

  heap->Alloc(4096, 4096,
              rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
              rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, true, &addr_top);

  CHECK(addr_top > addr_bottom);
  // The heap ends near 0x40000000.
  CHECK(addr_top > 0x1F000000);

  heap->Release(addr_bottom, nullptr);
  heap->Release(addr_top, nullptr);
}

REX_TEST_CASE("AllocFixed allocates at exact address", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x20000000;

  bool result =
      heap->AllocFixed(target, 4096, 4096,
                       rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(result);

  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(target, &info));
  CHECK(info.base_address == target);
  CHECK(info.state != 0);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("AllocFixed reserve only fails on a reserved region", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x21000000;

  bool first = heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationReserve,
                                rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(first);

  bool second =
      heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationReserve,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  CHECK_FALSE(second);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("AllocFixed commit on reserved region succeeds", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x21100000;

  bool reserve =
      heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationReserve,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(reserve);

  bool commit =
      heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  CHECK(commit);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("Protect changes page protection and returns old value", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  SECTION("Change to read-only") {
    u32 old_protect = 0;
    bool protect_result = heap->Protect(addr, 4096, rex::kernel::kMemoryProtectRead, &old_protect);
    REQUIRE(protect_result);

    CHECK(old_protect == (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite));

    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.protect == rex::kernel::kMemoryProtectRead);
  }

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("QueryRegionInfo returns correct allocation info", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096 * 4, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  SECTION("Query at allocation base") {
    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));

    CHECK(info.base_address == addr);
    CHECK(info.allocation_size == 4096 * 4);
    CHECK(info.region_size == 4096 * 4);
    CHECK(info.protect == (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite));
    CHECK(info.state != 0);
  }

  SECTION("Query in middle of allocation") {
    u32 mid = addr + 4096 * 2;
    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(mid, &info));

    CHECK(info.base_address == mid);
    CHECK(info.allocation_size == 4096 * 4);
    CHECK(info.region_size == 4096 * 2);
  }

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Release frees memory for reallocation", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x22000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x22000000;

  bool alloc1 =
      heap->AllocFixed(target, 4096, 4096,
                       rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(alloc1);

  u32 released_size = 0;
  bool release = heap->Release(target, &released_size);
  REQUIRE(release);
  CHECK(released_size == 4096);

  bool alloc2 =
      heap->AllocFixed(target, 4096, 4096,
                       rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  CHECK(alloc2);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("LookupHeap returns correct heap for address", "[kernel][heap]") {
  auto& memory = GetTestMemory();

  SECTION("Address in v00000000 range") {
    auto* heap = memory.LookupHeap(0x10000000);
    REQUIRE(heap != nullptr);
  }

  SECTION("Address in v40000000 range") {
    auto* heap = memory.LookupHeap(0x50000000);
    REQUIRE(heap != nullptr);
  }

  SECTION("Address in v80000000 range (XEX)") {
    auto* heap = memory.LookupHeap(0x82000000);
    REQUIRE(heap != nullptr);
  }

  SECTION("Address in the 0x7F000000 register range returns null") {
    auto* heap = memory.LookupHeap(0x7F000000);
    CHECK(heap == nullptr);
  }
}

REX_TEST_CASE("64KB page heap rounds to 64KB boundaries", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  SECTION("Small size rounds to 64KB") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapAllocation info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 65536);

    CHECK((addr % 65536) == 0);

    heap->Release(addr, nullptr);
  }
}

REX_TEST_CASE("Decommit removes commit flag but keeps reservation", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  rex::kernel::HeapAllocation info_before{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_before));
  CHECK((info_before.state & rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK((info_before.state & rex::kernel::kMemoryAllocationReserve) != 0);

  bool decommit = heap->Decommit(addr, 4096);
  REQUIRE(decommit);

  rex::kernel::HeapAllocation info_after{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_after));
  CHECK((info_after.state & rex::kernel::kMemoryAllocationCommit) == 0);
  CHECK((info_after.state & rex::kernel::kMemoryAllocationReserve) != 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Decommit partial region", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096 * 4, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  bool decommit = heap->Decommit(addr + 4096, 4096 * 2);
  REQUIRE(decommit);

  rex::kernel::HeapAllocation info_first{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_first));
  CHECK((info_first.state & rex::kernel::kMemoryAllocationCommit) != 0);

  rex::kernel::HeapAllocation info_mid{};
  REQUIRE(heap->QueryRegionInfo(addr + 4096, &info_mid));
  CHECK((info_mid.state & rex::kernel::kMemoryAllocationCommit) == 0);

  rex::kernel::HeapAllocation info_last{};
  REQUIRE(heap->QueryRegionInfo(addr + 4096 * 3, &info_last));
  CHECK((info_last.state & rex::kernel::kMemoryAllocationCommit) != 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Decommit and recommit cycle on 64KB heap (real usage pattern)", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  // 0x50000000 is served by the v40000000 heap with 64KB pages.
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      65536, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  // Decommit with type 0x4000 as NtFreeVirtualMemory does.
  bool decommit = heap->Decommit(addr, 65536);
  REQUIRE(decommit);

  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(addr, &info));
  CHECK(info.state == rex::kernel::kMemoryAllocationReserve);

  // Recommit with type 0x60001000 as NtAllocateVirtualMemory does.
  bool recommit =
      heap->AllocFixed(addr, 65536, 65536, rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(recommit);

  rex::kernel::HeapAllocation info_after{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_after));
  CHECK((info_after.state & rex::kernel::kMemoryAllocationCommit) != 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Repeated decommit of same page succeeds (idempotent)", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      65536, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  bool decommit1 = heap->Decommit(addr, 65536);
  REQUIRE(decommit1);

  bool decommit2 = heap->Decommit(addr, 65536);
  CHECK(decommit2);

  bool decommit3 = heap->Decommit(addr, 65536);
  CHECK(decommit3);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Decommit on 64KB heap uses 64KB granularity", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      65536, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  bool decommit = heap->Decommit(addr, 4096);
  REQUIRE(decommit);

  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(addr, &info));
  CHECK((info.state & rex::kernel::kMemoryAllocationCommit) == 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("TranslatePhysical masks to 29 bits", "[kernel][translation]") {
  auto& memory = GetTestMemory();

  // Physical addresses are masked with 0x1FFFFFFF, which is 29 bits.
  u8* ptr_low = memory.TranslatePhysical(0x00001000);
  u8* ptr_high = memory.TranslatePhysical(0xA0001000);

  CHECK(ptr_low == ptr_high);
}

REX_TEST_CASE("Physical heap vA0000000 (64KB pages, cached)", "[kernel][physical]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0xA0000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  CHECK(addr >= 0xA0000000);
  CHECK(addr < 0xC0000000);

  CHECK((addr % 65536) == 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Physical heap vC0000000 (16MB pages, uncached)", "[kernel][physical]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0xC0000000));
  REQUIRE(heap != nullptr);

  // The first 16MB is preallocated for GPU writeback.

  u32 addr = 0;
  bool result =
      heap->Alloc(16 * 1024 * 1024, 16 * 1024 * 1024,
                  rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                  rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  CHECK(addr >= 0xC0000000);
  CHECK(addr < 0xE0000000);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Physical heap vE0000000 (4KB pages, write-combine)", "[kernel][physical]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0xE0000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  CHECK(addr >= 0xE0000000);
  CHECK(addr < 0xFFD00000);

  CHECK((addr % 4096) == 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("A physical view allocation made from a release callback stays committed",
              "[kernel][physical]") {
  if (rex::memory::GetPageSize() > rex::kernel::kPageSize4KiB) {
    SKIP("Alloc waits for the watch lock that Release holds during the callbacks");
  }
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 released = AllocViewRange(view);

  u32 allocated = 0;
  CompetingCall competing([&view, &allocated] {
    return view.Alloc(kViewRangeSize, rex::kernel::kPageSize4KiB, kViewReserveCommit,
                      kViewReadWrite, true, &allocated);
  });
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(StartFromInvalidation, &competing);
  view.EnableAccessCallbacks(view.GetPhysicalAddress(released), kViewRangeSize, true, false);
  const bool release_result = view.Release(released);
  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);

  REQUIRE(release_result);
  REQUIRE(competing.finished_in_window);
  REQUIRE(competing.Finish());
  CHECK(allocated != released);
  const rex::kernel::HeapAllocation view_info = QueryRegion(view, allocated);
  CHECK((view_info.state & rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view_info.allocation_base == allocated);
  CHECK(view_info.allocation_size == kViewRangeSize);
  CHECK((QueryRegion(parent, view.GetPhysicalAddress(allocated)).state &
         rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view.Release(allocated));
}

REX_TEST_CASE("A physical view release holds off an allocation until both heaps are released",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 released = AllocViewRange(view);

  u32 allocated = 0;
  CompetingCall competing([&view, &allocated] {
    return view.Alloc(kViewRangeSize, rex::kernel::kPageSize4KiB, kViewReserveCommit,
                      kViewReadWrite, true, &allocated);
  });
  bool release_result = false;
  {
    ObservedCallScope observed(competing);
    release_result = view.Release(released);
  }

  REQUIRE(release_result);
  REQUIRE(competing.Finish());
  CHECK_FALSE(competing.finished_in_window);
  const rex::kernel::HeapAllocation view_info = QueryRegion(view, allocated);
  CHECK((view_info.state & rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view_info.allocation_base == allocated);
  CHECK(view_info.allocation_size == kViewRangeSize);
  CHECK((QueryRegion(parent, view.GetPhysicalAddress(allocated)).state &
         rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view.Release(allocated));
}

REX_TEST_CASE("A physical view decommit holds off a commit until both heaps are decommitted",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 address = AllocViewRange(view);

  CompetingCall competing([&view, address] {
    return view.AllocFixed(address, kViewRangeSize, rex::kernel::kPageSize4KiB,
                           rex::kernel::kMemoryAllocationCommit, kViewReadWrite);
  });
  bool decommit_result = false;
  {
    ObservedCallScope observed(competing);
    decommit_result = view.Decommit(address, kViewRangeSize);
  }

  REQUIRE(decommit_result);
  REQUIRE(competing.Finish());
  CHECK_FALSE(competing.finished_in_window);
  CHECK((QueryRegion(view, address).state & rex::kernel::kMemoryAllocationCommit) ==
        (QueryRegion(parent, view.GetPhysicalAddress(address)).state &
         rex::kernel::kMemoryAllocationCommit));
  CHECK(view.Release(address));
}

REX_TEST_CASE("A physical view protect holds off a commit until both heaps are protected",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 address = AllocViewRange(view);

  CompetingCall competing([&view, address] {
    return view.AllocFixed(address, kViewRangeSize, rex::kernel::kPageSize4KiB,
                           rex::kernel::kMemoryAllocationCommit, kViewReadWrite);
  });
  bool protect_result = false;
  {
    ObservedCallScope observed(competing);
    protect_result = view.Protect(address, kViewRangeSize, rex::kernel::kMemoryProtectRead);
  }

  REQUIRE(protect_result);
  REQUIRE(competing.Finish());
  CHECK_FALSE(competing.finished_in_window);
  u32 view_protect = 0;
  u32 parent_protect = 0;
  REQUIRE(view.QueryProtect(address, &view_protect));
  REQUIRE(parent.QueryProtect(view.GetPhysicalAddress(address), &parent_protect));
  CHECK(view_protect == parent_protect);
  CHECK(view.Release(address));
}

REX_TEST_CASE("LookupHeapByType selects correct heap", "[kernel][heap]") {
  auto& memory = GetTestMemory();

  SECTION("Virtual heap with 4KB pages") {
    auto* heap = memory.LookupHeapByType(false, 4096);
    REQUIRE(heap != nullptr);
  }

  SECTION("Virtual heap with 64KB pages") {
    auto* heap = memory.LookupHeapByType(false, 65536);
    REQUIRE(heap != nullptr);
  }

  SECTION("Physical heap with 4KB pages") {
    auto* heap = memory.LookupHeapByType(true, 4096);
    REQUIRE(heap != nullptr);
  }

  SECTION("Physical heap with 64KB pages") {
    auto* heap = memory.LookupHeapByType(true, 65536);
    REQUIRE(heap != nullptr);
  }

  SECTION("Physical heap with 16MB pages") {
    auto* heap = memory.LookupHeapByType(true, 16 * 1024 * 1024);
    REQUIRE(heap != nullptr);
  }
}

REX_TEST_CASE("Heap queries reject the page past the heap end", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = memory.LookupHeap(0x10000000);
  REQUIRE(heap != nullptr);
  const u32 past_end = heap->GetHeapBase() + heap->GetHeapSize();

  u32 size = 0xFFFFFFFF;
  CHECK_FALSE(heap->QuerySize(past_end, &size));
  CHECK(size == 0);

  u32 protect = 0xFFFFFFFF;
  CHECK_FALSE(heap->QueryProtect(past_end, &protect));
  CHECK(protect == 0);

  rex::kernel::HeapAllocation info{};
  CHECK_FALSE(heap->QueryRegionInfo(past_end, &info));
}

REX_TEST_CASE("The title range of a virtual heap ends below its system range", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  constexpr u32 kFlags =
      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;
  constexpr u32 kProtect = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
  for (const u32 inside : {0x10000000u, 0x40000000u}) {
    auto* heap = MutableHeap(memory.LookupHeap(inside));
    REQUIRE(heap != nullptr);
    u32 title = 0;
    u32 system = 0;
    REQUIRE(heap->Alloc(0x10000, 0x10000, kFlags, kProtect, true, &title));
    REQUIRE(heap->AllocSystemHeap(0x10000, 0x10000, kFlags, kProtect, false, &system));
    CHECK(system >= title + 0x10000);
    heap->Release(title, nullptr);
    heap->Release(system, nullptr);
  }
}

REX_TEST_CASE("QueryProtect reads a whole entry while Protect changes it", "[kernel][heap]") {
  constexpr u32 kToggles = 100000;
  constexpr u32 kReadOnly = rex::kernel::kMemoryProtectRead;
  constexpr u32 kReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;

  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  REQUIRE(heap->Alloc(4096, 4096,
                      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                      kReadWrite, false, &addr));

  std::atomic<bool> done{false};
  std::atomic<u32> unexpected{0};
  std::thread reader([&] {
    while (!done.load(std::memory_order_acquire)) {
      u32 protect = 0;
      if (!heap->QueryProtect(addr, &protect) || (protect != kReadOnly && protect != kReadWrite)) {
        unexpected.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });

  for (u32 i = 0; i < kToggles; ++i) {
    heap->Protect(addr, 4096, (i & 1) ? kReadWrite : kReadOnly, nullptr);
  }
  done.store(true, std::memory_order_release);
  reader.join();

  CHECK(unexpected.load() == 0);
  heap->Release(addr, nullptr);
}

namespace {

// Replays the allocator's scan with a plain page-per-page model, so the range finder can be
// checked against an independent first fit.
class RangeModel {
 public:
  static constexpr u32 kBase = 0x20000000;
  static constexpr u32 kPage = 4096;
  static constexpr u32 kWindowPages = 512;
  static constexpr u32 kPadPages = 64;  // The rounded up high bound can reach past the window.

  RangeModel() : used_(kWindowPages + kPadPages, false) {}

  // Returns the expected base address, or 0 when the scan finds no run.
  u32 Alloc(u32 low, u32 high, u32 count, u32 alignment, bool top_down) {
    low = rex::RoundUpPow2(low, alignment);
    high = rex::RoundUpPow2(high, alignment);
    const u32 low_page = (low - 0) / kPage - kBase / kPage;
    const u32 high_page = (high - 0) / kPage - kBase / kPage;
    const u32 stride = alignment / kPage;
    const u32 max_base = high_page + 1 - count;
    auto fits = [&](u32 base) {
      for (u32 i = 0; i < count; ++i) {
        if (used_[base + i]) {
          return false;
        }
      }
      return true;
    };
    if (top_down) {
      for (i64 base = max_base - max_base % stride; base >= low_page; base -= stride) {
        if (fits(static_cast<u32>(base))) {
          return Mark(static_cast<u32>(base), count);
        }
      }
    } else {
      for (u32 base = low_page; base <= max_base; base += stride) {
        if (fits(base)) {
          return Mark(base, count);
        }
      }
    }
    return 0;
  }

  void Free(u32 address, u32 count) {
    const u32 first = (address - kBase) / kPage;
    for (u32 i = 0; i < count; ++i) {
      used_[first + i] = false;
    }
  }

 private:
  u32 Mark(u32 base, u32 count) {
    for (u32 i = 0; i < count; ++i) {
      used_[base + i] = true;
    }
    return kBase + base * kPage;
  }

  std::vector<bool> used_;
};

}  // namespace

REX_TEST_CASE("AllocRange picks the same range as a page by page first fit", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(RangeModel::kBase));
  REQUIRE(heap != nullptr);

  struct Live {
    u32 address;
    u32 count;
  };
  std::vector<Live> live;
  RangeModel model;
  std::mt19937 rng(0xB0A1);
  constexpr u32 kAlignments[] = {4096, 8192, 16384, 65536, 262144};

  for (u32 iteration = 0; iteration < 4000; ++iteration) {
    if (!live.empty() && (rng() % 100) < 45) {
      const size_t index = rng() % live.size();
      REQUIRE(heap->Release(live[index].address, nullptr));
      model.Free(live[index].address, live[index].count);
      live[index] = live.back();
      live.pop_back();
      continue;
    }
    const u32 count = (rng() % 10 == 0) ? 40 + rng() % 40 : 1 + rng() % 24;
    const u32 alignment = kAlignments[rng() % 5];
    const bool top_down = (rng() & 1) != 0;
    const u32 low_page = rng() % RangeModel::kWindowPages;
    const u32 high_page = low_page + rng() % (RangeModel::kWindowPages - low_page);
    const u32 low = RangeModel::kBase + low_page * RangeModel::kPage;
    const u32 high = RangeModel::kBase + high_page * RangeModel::kPage + RangeModel::kPage - 1;
    if (rex::RoundUpPow2(high, alignment) < rex::RoundUpPow2(low, alignment) ||
        count > (rex::RoundUpPow2(high, alignment) - rex::RoundUpPow2(low, alignment)) /
                        RangeModel::kPage +
                    1) {
      continue;  // The heap rejects these before it scans.
    }
    const u32 expected = model.Alloc(low, high, count, alignment, top_down);
    u32 address = 0;
    const bool ok = heap->AllocRange(low, high, count * RangeModel::kPage, alignment,
                                     rex::kernel::kMemoryAllocationReserve,
                                     rex::kernel::kMemoryProtectRead, top_down, &address);
    REQUIRE(ok == (expected != 0));
    REQUIRE(address == expected);
    if (ok) {
      live.push_back({address, count});
    }
  }
  for (const Live& entry : live) {
    REQUIRE(heap->Release(entry.address, nullptr));
  }
}

REX_TEST_CASE("Concurrent allocation, query and release never share a page", "[kernel][heap]") {
  constexpr u32 kThreads = 4;
  constexpr u32 kCycles = 3000;
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  std::atomic<u32> failures{0};
  std::vector<std::thread> threads;
  for (u32 t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937 rng(t + 1);
      for (u32 i = 0; i < kCycles; ++i) {
        const u32 protect = (i & 1) ? rex::kernel::kMemoryProtectRead
                                    : rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
        const u32 size = 4096 * (1 + rng() % 4);
        u32 address = 0;
        if (!heap->Alloc(size, 4096,
                         rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                         protect, (rng() & 1) != 0, &address)) {
          failures.fetch_add(1);
          continue;
        }
        if (protect & rex::kernel::kMemoryProtectWrite) {
          auto* bytes = static_cast<std::atomic<u32>*>(
              static_cast<void*>(memory.TranslateVirtual(address)));
          bytes->store(t + 1);
          std::this_thread::yield();
          if (bytes->load() != t + 1) {
            failures.fetch_add(1);
          }
        }
        u32 queried = 0;
        if (!heap->QueryProtect(address, &queried) || queried != protect) {
          failures.fetch_add(1);
        }
        if (!heap->Release(address, nullptr)) {
          failures.fetch_add(1);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(failures.load() == 0);
}

REX_TEST_CASE("Restoring a page table makes the range scan see the restored pages",
              "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);
  constexpr u32 kReserve = rex::kernel::kMemoryAllocationReserve;
  constexpr u32 kProtect = rex::kernel::kMemoryProtectRead;

  const auto before = heap->CapturePageState();
  u32 first = 0;
  REQUIRE(heap->AllocRange(0x20000000, 0x20100000, 0x4000, 4096, kReserve, kProtect, false, &first));
  REQUIRE(first == 0x20000000);
  REQUIRE(heap->RestorePageState(before));

  u32 again = 0;
  REQUIRE(heap->AllocRange(0x20000000, 0x20100000, 0x4000, 4096, kReserve, kProtect, false, &again));
  CHECK(again == first);
  REQUIRE(heap->Release(again, nullptr));

  // A page table captured with a region in it must make the scan skip that region.
  REQUIRE(heap->AllocRange(0x20000000, 0x20100000, 0x4000, 4096, kReserve, kProtect, false, &first));
  const auto with_region = heap->CapturePageState();
  REQUIRE(heap->Release(first, nullptr));
  REQUIRE(heap->RestorePageState(with_region));
  u32 next = 0;
  REQUIRE(heap->AllocRange(0x20000000, 0x20100000, 0x4000, 4096, kReserve, kProtect, false, &next));
  CHECK(next == first + 0x4000);
  REQUIRE(heap->Release(next, nullptr));
  REQUIRE(heap->Release(first, nullptr));
}

namespace {

using BenchClock = std::chrono::steady_clock;

template <typename F>
double BestNsPerOp(u32 ops, F&& body) {
  double best = 1e30;
  for (int round = 0; round < 5; ++round) {
    const auto start = BenchClock::now();
    body();
    const double ns =
        std::chrono::duration<double, std::nano>(BenchClock::now() - start).count() / ops;
    best = std::min(best, ns);
  }
  return best;
}

}  // namespace

// Hidden: run by name, prints ns per operation. BENCH lines feed the report.
REX_TEST_CASE("Heap fast path benchmarks", "[.heap-bench]") {
  auto& memory = GetTestMemory();
  constexpr u32 kRw = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
  constexpr u32 kReserveCommit =
      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;

  {
    auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
    u32 address = 0;
    REQUIRE(heap->Alloc(4096, 4096, kReserveCommit, kRw, false, &address));
    volatile u32 sink = 0;
    const double ns = BestNsPerOp(100000, [&] {
      for (u32 i = 0; i < 100000; ++i) {
        u32 protect = 0;
        const auto* looked_up = memory.LookupHeap(address);
        MutableHeap(looked_up)->QueryProtect(address, &protect);
        sink = sink + protect;
      }
    });
    std::printf("BENCH LookupHeap+QueryProtect: %.1f ns/op\n", ns);
    heap->Release(address, nullptr);
  }

  // A 4 KB heap with holes among reserved pages: a two page request has to walk past every hole.
  for (const u32 hole_every : {2u, 8u}) {
    auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
    std::vector<u32> pages(4096);
    for (u32& page : pages) {
      REQUIRE(heap->Alloc(4096, 4096, rex::kernel::kMemoryAllocationReserve, kRw, false, &page));
    }
    for (size_t i = 0; i < pages.size(); i += hole_every) {
      REQUIRE(heap->Release(pages[i], nullptr));
    }
    for (bool top_down : {false, true}) {
      const double ns = BestNsPerOp(10000, [&] {
        for (u32 i = 0; i < 10000; ++i) {
          u32 address = 0;
          if (heap->Alloc(8192, 4096, rex::kernel::kMemoryAllocationReserve, kRw, top_down,
                          &address)) {
            heap->Release(address, nullptr);
          }
        }
      });
      std::printf("BENCH 4KB heap, 1 free page in %u (%s) alloc+release: %.1f ns/op\n", hole_every,
                  top_down ? "top-down" : "bottom-up", ns);
    }
    for (size_t i = 0; i < pages.size(); ++i) {
      if (i % hole_every != 0) {
        REQUIRE(heap->Release(pages[i], nullptr));
      }
    }
  }

  // The physical heap scans its parent top down, past the fragments of earlier allocations.
  {
    auto* heap = MutableHeap(memory.LookupHeap(0xA0000000));
    std::vector<u32> blocks(1024);
    for (u32& block : blocks) {
      REQUIRE(heap->Alloc(0x10000, 0x10000, rex::kernel::kMemoryAllocationReserve, kRw, true,
                          &block));
    }
    for (size_t i = 0; i < blocks.size(); i += 2) {
      REQUIRE(heap->Release(blocks[i], nullptr));
    }
    const double ns = BestNsPerOp(10000, [&] {
      for (u32 i = 0; i < 10000; ++i) {
        u32 address = 0;
        if (heap->Alloc(0x20000, 0x10000, rex::kernel::kMemoryAllocationReserve, kRw, true,
                        &address)) {
          heap->Release(address, nullptr);
        }
      }
    });
    std::printf("BENCH fragmented physical 64KB heap alloc+release: %.1f ns/op\n", ns);
    for (size_t i = 1; i < blocks.size(); i += 2) {
      REQUIRE(heap->Release(blocks[i], nullptr));
    }
  }

  // Committed alloc and free on an empty heap, the common NtAllocateVirtualMemory pattern.
  {
    auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
    const double ns = BestNsPerOp(10000, [&] {
      for (u32 i = 0; i < 10000; ++i) {
        u32 address = 0;
        if (heap->Alloc(0x10000, 4096, kReserveCommit, kRw, false, &address)) {
          heap->Release(address, nullptr);
        }
      }
    });
    std::printf("BENCH empty 4KB heap committed alloc+release: %.1f ns/op\n", ns);
  }
}

REX_TEST_CASE("QuerySize and a one page QueryRangeAccess follow the page entry", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  constexpr u32 kReadOnly = rex::kernel::kMemoryProtectRead;
  constexpr u32 kReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
  u32 addr = 0;
  REQUIRE(heap->Alloc(0x3000, 4096,
                      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                      kReadWrite, false, &addr));
  u32 size = 0;
  REQUIRE(heap->QuerySize(addr + 0x1000, &size));
  CHECK(size == 0x3000);
  CHECK(heap->QueryRangeAccess(addr, addr) == rex::memory::PageAccess::kReadWrite);
  REQUIRE(heap->Protect(addr, 0x1000, kReadOnly, nullptr));
  CHECK(heap->QueryRangeAccess(addr, addr) == rex::memory::PageAccess::kReadOnly);
  CHECK(heap->QueryRangeAccess(addr, addr + 0x1FFF) == rex::memory::PageAccess::kReadOnly);
  CHECK(heap->QueryRangeAccess(addr + 0x1000, addr + 0x1000) == rex::memory::PageAccess::kReadWrite);
  heap->Release(addr, nullptr);
  CHECK(heap->QueryRangeAccess(addr, addr) == rex::memory::PageAccess::kNoAccess);
}
