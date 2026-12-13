/**
 * @file        tests/unit/gpu/xenos_base_test.cpp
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
#include <thread>
#include <utility>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/xenos/register.h>
#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "gpu/xenos/shared_memory.h"
#include "test_memory.h"

namespace {

using rex::test::FakeDriverContext;
using rex::test::FakeTitleContext;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr rex::u32 kWritePointerRegister = 0x01C5;

void Put(rex::kernel::GuestAddressSpace& memory, rex::u32 physical, rex::u32 value) {
  *memory.TranslatePhysical<be_u32*>(physical) = value;
}

rex::u32 Get(rex::kernel::GuestAddressSpace& memory, rex::u32 physical) {
  return memory.TranslatePhysical<const be_u32*>(physical)->Load(std::memory_order_acquire);
}

template <typename Done>
bool WaitFor(Done done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return done();
}

struct Ring {
  rex::u32 base = 0;
  rex::u32 writeback = 0;
  rex::u32 target = 0;
  rex::u32 count = 0;
};

Ring Submit(rex::kernel::GuestAddressSpace& memory, rex::gpu::null::NullXenosGraphicsDriver& driver,
            rex::xenos::Endian endian) {
  const rex::u32 block = memory.SystemHeapAlloc(0x2000, 0x1000, rex::kernel::kSystemHeapPhysical);
  Ring ring;
  ring.base = memory.GetPhysicalAddress(block);
  ring.writeback = ring.base + 0x1000;
  ring.target = ring.base + 0x1100;
  const auto swap = std::to_underlying(endian);
  const rex::u32 packets[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      ring.target | swap,
      0xCAFEF00D,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_SHD, 3),
      0,
      (ring.target + 4) | swap,
      0x12345678,
  };
  ring.count = static_cast<rex::u32>(std::size(packets));
  for (rex::u32 i = 0; i < ring.count; ++i) {
    Put(memory, ring.base + i * 4, packets[i]);
  }
  driver.InitializeRingBuffer(ring.base, 9);
  driver.EnableReadPointerWriteBack(ring.writeback, 6);
  driver.WriteRegister(kWritePointerRegister, ring.count);
  return ring;
}

class TestSharedMemory final : public rex::gpu::SharedMemory {
 public:
  /** A sparse_granularity_log2 other than UINT32_MAX makes the host memory sparse. */
  explicit TestSharedMemory(FakeTitleContext& title, rex::u32 sparse_granularity_log2 = UINT32_MAX)
      : SharedMemory(title, title) {
    InitializeCommon();
    if (sparse_granularity_log2 != UINT32_MAX) {
      InitializeSparseHostGPUMemory(sparse_granularity_log2);
    }
  }

  rex::u32 PageSizeLog2() const { return GetPageSizeLog2(); }

  rex::u32 uploads = 0;
  rex::u64 pages = 0;
  bool record = false;
  std::vector<std::pair<rex::u32, rex::u32>> recorded;
  /** The sparse allocations made, in allocations. */
  rex::u64 sparse_allocations = 0;

 protected:
  bool AllocateSparseHostGPUMemoryRange(rex::u32, rex::u32 length_allocations) override {
    sparse_allocations += length_allocations;
    return true;
  }
  bool UploadRanges(const std::vector<std::pair<rex::u32, rex::u32>>& ranges) override {
    ++uploads;
    for (const auto& [start, count] : ranges) {
      pages += count;
      if (record) {
        recorded.emplace_back(start, count);
      }
      MarkRangeValid(start << GetPageSizeLog2(), count << GetPageSizeLog2(), false);
    }
    return true;
  }
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "null command processor runs a ring", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const Ring ring = Submit(memory, driver, rex::xenos::Endian::k8in32);
  CHECK(WaitFor([&] { return Get(memory, ring.writeback) == ring.count; }));
  CHECK(Get(memory, ring.target) == 0xCAFEF00D);
  CHECK(Get(memory, ring.target + 4) == 0x12345678);

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "fence write is release ordered", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const Ring ring = Submit(memory, driver, rex::xenos::Endian::k8in32);
  REQUIRE(WaitFor([&] { return Get(memory, ring.writeback) == ring.count; }));
  driver.DetachTitle();

  const auto stores = title.GetStores();
  const rex::u32 fence_address = ring.target + 4;
  const auto fence = std::ranges::find_if(
      stores, [&](const FakeTitleContext::Store& store) { return store.address == fence_address; });
  REQUIRE(fence != stores.end());
  CHECK(fence->value == 0x12345678);
  const auto writeback = std::ranges::find_if(stores, [&](const FakeTitleContext::Store& store) {
    return store.address == ring.writeback && store.value == ring.count;
  });
  REQUIRE(writeback != stores.end());
  CHECK(writeback->value == ring.count);
  CHECK(fence < writeback);
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "write listener invalidates shared memory", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  REQUIRE(title.listeners.size() == 1);

  constexpr rex::u32 kStart = 0x10000;
  constexpr rex::u32 kLength = 0x1000;
  REQUIRE(shared.RequestRange(kStart, kLength));
  CHECK(shared.uploads == 1);
  REQUIRE(shared.RequestRange(kStart, kLength));
  CHECK(shared.uploads == 1);

  title.listeners[0]->OnPhysicalWrite({kStart, kLength}, true);
  REQUIRE(shared.RequestRange(kStart, kLength));
  CHECK(shared.uploads == 2);
}

REX_TEST_CASE_METHOD(Fixture, "A request allocates the sparse memory of pages a resolve made valid",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title, 16);

  shared.RangeWrittenByGPU(0x200000, 0x10000);
  CHECK(shared.sparse_allocations == 0);
  REQUIRE(shared.RequestRange(0x200000, 0x10000));
  CHECK(shared.sparse_allocations == 1);
  CHECK(shared.uploads == 0);
}

REX_TEST_CASE_METHOD(Fixture,
                     "RequestRanges allocates the sparse memory of every range, valid or not",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title, 16);

  shared.RangeWrittenByGPU(0x400000, 0x10000);
  shared.RangeWrittenByGPU(0x600000, 0x10000);
  const std::pair<rex::u32, rex::u32> valid[] = {{0x400000, 0x10000}, {0x600000, 0x10000}};
  REQUIRE(shared.RequestRanges(valid, std::size(valid)));
  CHECK(shared.sparse_allocations == 2);
  CHECK(shared.uploads == 0);

  // The invalid range comes first, so the resolved range after it must still be allocated.
  shared.RangeWrittenByGPU(0xA00000, 0x10000);
  const std::pair<rex::u32, rex::u32> mixed[] = {{0x800000, 0x10000}, {0xA00000, 0x10000}};
  REQUIRE(shared.RequestRanges(mixed, std::size(mixed)));
  CHECK(shared.sparse_allocations == 4);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "An all-valid RequestRange takes no write-watch lock",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  REQUIRE(shared.RequestRange(0x100000, 0x10000));
  CHECK(shared.uploads == 1);
  const rex::u64 locks = title.GetWriteWatchLockCount();
  REQUIRE(shared.RequestRange(0x100000, 0x10000));
  CHECK(title.GetWriteWatchLockCount() == locks);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "One invalid page uploads only that page",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);
  shared.record = true;
  const rex::u32 page_size_log2 = shared.PageSizeLog2();
  constexpr rex::u32 kStart = 0x100000;

  REQUIRE(shared.RequestRange(kStart, 16 << page_size_log2));
  {
    auto lock = shared.AcquireLock();
    shared.OnPhysicalWrite({kStart + (5 << page_size_log2), 1}, true);
  }
  REQUIRE(shared.RequestRange(kStart, 16 << page_size_log2));
  CHECK(shared.uploads == 2);
  CHECK(shared.pages == 17);
  REQUIRE(shared.recorded.size() == 2);
  CHECK(shared.recorded[1] == std::pair<rex::u32, rex::u32>((kStart >> page_size_log2) + 5, 1));
}

REX_TEST_CASE_METHOD(Fixture,
                     "An all-valid RequestRange stays valid while a neighbor page is invalidated",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);
  const rex::u32 page_size_log2 = shared.PageSizeLog2();
  constexpr rex::u32 kStart = 0x100000;
  const rex::u32 length = 2 << page_size_log2;
  // The neighbor page shares the 64-page word of valid bits with the requested pages.
  const rex::PhysicalRange neighbor{kStart + (8 << page_size_log2), 1};

  REQUIRE(shared.RequestRange(kStart, length));
  {
    auto lock = shared.AcquireLock();
    shared.OnPhysicalWrite(neighbor, true);
  }
  const rex::u64 locks = title.GetWriteWatchLockCount();
  REQUIRE(shared.RequestRange(kStart, length));
  CHECK(title.GetWriteWatchLockCount() == locks);
  CHECK(shared.uploads == 1);

  std::atomic<bool> stop = false;
  std::atomic<rex::u64> writes = 0;
  std::thread writer([&] {
    while (!stop.load(std::memory_order_acquire)) {
      auto lock = shared.AcquireLock();
      shared.OnPhysicalWrite(neighbor, true);
      writes.fetch_add(1, std::memory_order_relaxed);
    }
  });
  const bool started = WaitFor([&] { return writes.load(std::memory_order_relaxed) != 0; });
  // Keep requesting until enough writes have landed during the requests.
  const rex::u64 writes_before = writes.load(std::memory_order_relaxed);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  int requests = 0;
  int failed = 0;
  while (requests < 10000 || (writes.load(std::memory_order_relaxed) - writes_before < 100 &&
                              std::chrono::steady_clock::now() < deadline)) {
    failed += shared.RequestRange(kStart, length) ? 0 : 1;
    ++requests;
  }
  const rex::u64 writes_during = writes.load(std::memory_order_relaxed) - writes_before;
  stop.store(true, std::memory_order_release);
  writer.join();
  REQUIRE(started);
  CHECK(writes_during > 0);
  CHECK(failed == 0);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "An all-valid RequestRanges takes no write-watch lock",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  // Overlapping, adjacent and empty ranges.
  const std::pair<rex::u32, rex::u32> ranges[] = {
      {0x110000, 0x10000}, {0x100000, 0x10000}, {0x108000, 0x10000}, {0x400000, 0}};
  REQUIRE(shared.RequestRanges(ranges, std::size(ranges)));
  CHECK(shared.uploads == 1);
  const rex::u64 locks = title.GetWriteWatchLockCount();
  REQUIRE(shared.RequestRanges(ranges, std::size(ranges)));
  CHECK(title.GetWriteWatchLockCount() == locks);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "RequestRanges fails for an out-of-bounds range after a valid one",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  constexpr rex::u32 kSize = rex::gpu::SharedMemory::kBufferSize;

  REQUIRE(shared.RequestRange(0x100000, 0x10000));
  const std::pair<rex::u32, rex::u32> ranges[] = {{0x100000, 0x10000}, {kSize - 0x1000, 0x2000}};
  CHECK_FALSE(shared.RequestRanges(ranges, std::size(ranges)));
  CHECK(shared.uploads == 1);
}

namespace {

struct WaitRings {
  rex::u32 first = 0;
  rex::u32 first_count = 0;
  rex::u32 second = 0;
  rex::u32 second_count = 0;
  rex::u32 gate = 0;
  rex::u32 first_marker = 0;
  rex::u32 second_marker = 0;
};

// The first ring waits on memory the second step writes, then stores a marker. The second ring only
// stores a marker.
WaitRings BuildWaitRings(rex::kernel::GuestAddressSpace& memory) {
  const rex::u32 block = memory.SystemHeapAlloc(0x2000, 0x1000, rex::kernel::kSystemHeapPhysical);
  WaitRings rings;
  const rex::u32 base = memory.GetPhysicalAddress(block);
  rings.first = base;
  rings.second = base + 0x400;
  rings.gate = base + 0x1200;
  rings.first_marker = base + 0x1100;
  rings.second_marker = base + 0x1104;
  const auto swap = std::to_underlying(rex::xenos::Endian::k8in32);
  const rex::u32 first[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
      0x13,
      rings.gate | swap,
      1,
      0xFFFFFFFF,
      0x0A,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.first_marker | swap,
      0x11111111,
  };
  const rex::u32 second[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.second_marker | swap,
      0x22222222,
  };
  rings.first_count = static_cast<rex::u32>(std::size(first));
  rings.second_count = static_cast<rex::u32>(std::size(second));
  for (rex::u32 i = 0; i < rings.first_count; ++i) {
    Put(memory, rings.first + i * 4, first[i]);
  }
  for (rex::u32 i = 0; i < rings.second_count; ++i) {
    Put(memory, rings.second + i * 4, second[i]);
  }
  return rings;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture,
                     "a ring buffer set up while the processor waits on memory does not block the "
                     "caller",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const WaitRings rings = BuildWaitRings(memory);
  driver.InitializeRingBuffer(rings.first, 9);
  driver.WriteRegister(kWritePointerRegister, rings.first_count);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  std::atomic<bool> returned{false};
  std::thread guest([&] {
    driver.InitializeRingBuffer(rings.second, 9);
    returned.store(true);
    Put(memory, rings.gate, 1);
  });
  const bool call_returned = WaitFor([&] { return returned.load(); });
  CHECK(call_returned);
  if (!call_returned) {
    Put(memory, rings.gate, 1);
  }
  guest.join();
  CHECK(WaitFor([&] { return Get(memory, rings.first_marker) == 0x11111111; }));

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture,
                     "a ring buffer set up during a memory wait applies before the next packet",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const WaitRings rings = BuildWaitRings(memory);
  driver.InitializeRingBuffer(rings.first, 9);
  driver.WriteRegister(kWritePointerRegister, rings.first_count);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  driver.InitializeRingBuffer(rings.second, 9);
  driver.WriteRegister(kWritePointerRegister, rings.second_count);
  Put(memory, rings.gate, 1);

  CHECK(WaitFor([&] { return Get(memory, rings.first_marker) == 0x11111111; }));
  CHECK(WaitFor([&] { return Get(memory, rings.second_marker) == 0x22222222; }));

  driver.DetachTitle();
  driver.Shutdown();
}
