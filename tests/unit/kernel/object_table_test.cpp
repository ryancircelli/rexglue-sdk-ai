/**
 * @file        tests/unit/kernel/object_table_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <rex/kernel/types/status.h>
#include <rex/kernel/object/xam_object.h>
#include <rex/kernel/object/object_table.h>

#include "kernel/object_table.h"

using rex::kernel::AddOptions;
using rex::kernel::EventObject;
using rex::kernel::ObjectTable;
using rex::kernel::ObjectType;
using rex::kernel::SemaphoreObject;
using rex::kernel::ToXStatus;
using rex::kernel::X_HANDLE;
using rex::kernel::X_STATUS;

namespace {

class CountedXAMObject final : public rex::kernel::IXAMObject {
 public:
  static constexpr rex::u32 kTag = 0x434E5431;

  explicit CountedXAMObject(int& destroyed) : destroyed_(destroyed) {}
  ~CountedXAMObject() override { ++destroyed_; }

  [[nodiscard]] rex::u32 GetTag() const override { return kTag; }

 private:
  int& destroyed_;
};

class OtherXAMObject final : public rex::kernel::IXAMObject {
 public:
  static constexpr rex::u32 kTag = 0x4F544852;

  [[nodiscard]] rex::u32 GetTag() const override { return kTag; }
};

rex::kernel::X_HANDLE AddEvent(ObjectTable& table, std::string_view name = {}) {
  auto added = table.Emplace<EventObject>(AddOptions{name, {}}, true, false);
  REQUIRE(added.has_value());
  return *added;
}

}  // namespace

REX_TEST_CASE("ObjectTable first handle is slot 1 not 0", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  CHECK(AddEvent(table) == 0xF8000004);
}

REX_TEST_CASE("ObjectTable gives each object a unique 4 aligned handle", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE a = AddEvent(table);
  const rex::kernel::X_HANDLE b = AddEvent(table);
  CHECK(a != b);
  CHECK((a & 3) == 0);
  CHECK((b & 3) == 0);
  CHECK(b == a + 4);
}

REX_TEST_CASE("ObjectTable Get is type checked", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  CHECK(table.Get<EventObject>(handle));
  CHECK_FALSE(table.Get<SemaphoreObject>(handle));
  CHECK(table.Get(handle).GetType() == ObjectType::kEvent);
}

REX_TEST_CASE("ObjectTable Get checks the tag of an XAM object", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  int destroyed = 0;
  auto added = table.Emplace<CountedXAMObject>(AddOptions{}, destroyed);
  REQUIRE(added.has_value());
  CHECK(table.Get<CountedXAMObject>(*added));
  CHECK_FALSE(table.Get<OtherXAMObject>(*added));
  CHECK_FALSE(table.Get<EventObject>(*added));
  CHECK(table.Get(*added).GetType() == ObjectType::kXAM);
}

REX_TEST_CASE("ObjectTable destroys an XAM object when its last handle closes",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  int destroyed = 0;
  auto added = table.Emplace<CountedXAMObject>(AddOptions{}, destroyed);
  REQUIRE(added.has_value());
  CHECK(destroyed == 0);
  REQUIRE(table.Close(*added).has_value());
  CHECK(destroyed == 1);
}

REX_TEST_CASE("ObjectTable Get rejects 0 pseudo and unknown handles", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  AddEvent(table);
  CHECK_FALSE(table.Get(0));
  CHECK_FALSE(table.Get(0xFFFFFFFF));
  CHECK_FALSE(table.Get(0xFFFFFFFE));
  CHECK_FALSE(table.Get(0xF8FFFFF0));
  CHECK_FALSE(table.Get(0x12345678));
}

REX_TEST_CASE("ObjectTable Duplicate gives a new handle to the same object",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  auto duplicated = table.Duplicate(handle);
  REQUIRE(duplicated.has_value());
  const rex::kernel::X_HANDLE copy = *duplicated;
  CHECK(copy != handle);
  CHECK(&*table.Get<EventObject>(handle) == &*table.Get<EventObject>(copy));
  CHECK(ToXStatus(table.Duplicate(0xF8FFFFF0)) == rex::kernel::X_STATUS_INVALID_HANDLE);
}

REX_TEST_CASE("ObjectTable Close removes at zero and reports bad handles",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  CHECK(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK_FALSE(table.Get(handle));
  CHECK(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_INVALID_HANDLE);
  CHECK(ToXStatus(table.Close(0)) == rex::kernel::X_STATUS_INVALID_HANDLE);
  CHECK(ToXStatus(table.Close(0xFFFFFFFF)) == rex::kernel::X_STATUS_INVALID_HANDLE);
}

REX_TEST_CASE("ObjectTable Open gives each call its own handle", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  auto first = table.Open(table.Get(handle));
  auto second = table.Open(table.Get(handle));
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(*first != handle);
  CHECK(*second != *first);
  CHECK(ToXStatus(table.Close(*first)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(ToXStatus(table.Close(*first)) == rex::kernel::X_STATUS_INVALID_HANDLE);
  CHECK(table.Get(handle));
  CHECK(table.Get(*second));
}

REX_TEST_CASE("ObjectTable Reference keeps the object after its last handle closes",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  {
    auto pin = table.Get(handle);
    REQUIRE(ToXStatus(table.Reference(pin)) == rex::kernel::X_STATUS_SUCCESS);
  }
  CHECK(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK_FALSE(table.Get(handle));
  CHECK(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_INVALID_HANDLE);
  CHECK(table.GetAll().size() == 1);
}

REX_TEST_CASE("ObjectTable Dereference destroys the object once no handle is left",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  auto pin = table.Get(handle);
  REQUIRE(ToXStatus(table.Reference(pin)) == rex::kernel::X_STATUS_SUCCESS);
  REQUIRE(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(ToXStatus(table.Dereference(pin)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(table.GetAll().empty());
  CHECK(ToXStatus(table.Reference(pin)) == rex::kernel::X_STATUS_INVALID_HANDLE);
}

REX_TEST_CASE("ObjectTable Dereference leaves an object that still has a handle",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  auto pin = table.Get(handle);
  REQUIRE(ToXStatus(table.Reference(pin)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(ToXStatus(table.Dereference(pin)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(table.Get(handle));
  CHECK(ToXStatus(table.Dereference(pin)) == rex::kernel::X_STATUS_INVALID_PARAMETER);
}

REX_TEST_CASE("ObjectTable GetByAddress finds an object that has no handle of the title",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  auto added =
      table.Emplace<EventObject>(AddOptions{{}, rex::kernel::ObjectBlock{0x2000}}, true, false);
  REQUIRE(added.has_value());
  CHECK(table.GetByAddress(0x2000));
  CHECK_FALSE(table.GetByAddress(0x2004));
  {
    auto pin = table.Get(*added);
    REQUIRE(ToXStatus(table.Reference(pin)) == rex::kernel::X_STATUS_SUCCESS);
  }
  REQUIRE(ToXStatus(table.Close(*added)) == rex::kernel::X_STATUS_SUCCESS);
  auto found = table.GetByAddress(0x2000);
  REQUIRE(found);
  CHECK(ToXStatus(table.Dereference(found)) == rex::kernel::X_STATUS_SUCCESS);
  found.Reset();
  CHECK_FALSE(table.GetByAddress(0x2000));
}

REX_TEST_CASE("ObjectTable keeps a pinned object alive across Close",
              "[kernel][object_table][pin]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  auto pin = table.Get<EventObject>(handle);
  REQUIRE(pin);
  CHECK(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK_FALSE(table.Get(handle));
  CHECK(pin->event != nullptr);
}

REX_TEST_CASE("ObjectTable destroys on the last pin when another thread closed first",
              "[kernel][object_table][pin]") {
  for (int round = 0; round < 200; ++round) {
    ObjectTable table(nullptr);
    const rex::kernel::X_HANDLE handle = AddEvent(table);
    std::atomic<bool> pinned{false};
    std::atomic<bool> closed{false};
    std::thread holder([&] {
      auto pin = table.Get<EventObject>(handle);
      pinned = true;
      while (!closed) {
        std::this_thread::yield();
      }
      pin->event->Set();
    });
    while (!pinned) {
      std::this_thread::yield();
    }
    REQUIRE(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
    closed = true;
    holder.join();
  }
}

REX_TEST_CASE("ObjectTable names are case insensitive and collide",
              "[kernel][object_table][names]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table, "Alpha");
  auto found = table.OpenByName("ALPHA");
  REQUIRE(found.has_value());
  CHECK(*found != handle);
  CHECK(&*table.Get<EventObject>(*found) == &*table.Get<EventObject>(handle));
  CHECK(ToXStatus(table.AddName("alpha", 0xF8000008)) ==
        rex::kernel::X_STATUS_OBJECT_NAME_COLLISION);
  auto missing = table.OpenByName("Missing");
  CHECK(ToXStatus(missing) == rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
  CHECK(missing.value_or(rex::kernel::kXInvalidHandleValue) == rex::kernel::kXInvalidHandleValue);
}

REX_TEST_CASE("ObjectTable OpenByName gives each open its own handle",
              "[kernel][object_table][names]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table, "Beta");
  auto opened = table.OpenByName("Beta");
  REQUIRE(opened.has_value());
  CHECK(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK_FALSE(table.Get(handle));
  CHECK(table.Get(*opened));
  auto again = table.OpenByName("Beta");
  REQUIRE(again.has_value());
  CHECK(ToXStatus(table.Close(*opened)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(ToXStatus(table.Close(*again)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(ToXStatus(table.OpenByName("Beta")) == rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
}

REX_TEST_CASE("ObjectTable keeps a name while any handle is open",
              "[kernel][object_table][names]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table, "Gamma");
  auto duplicated = table.Duplicate(handle);
  REQUIRE(duplicated.has_value());
  REQUIRE(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
  auto found = table.OpenByName("Gamma");
  REQUIRE(found.has_value());
  CHECK(ToXStatus(table.AddName("Gamma", 0xF8000010)) ==
        rex::kernel::X_STATUS_OBJECT_NAME_COLLISION);
  REQUIRE(ToXStatus(table.Close(*duplicated)) == rex::kernel::X_STATUS_SUCCESS);
  REQUIRE(ToXStatus(table.Close(*found)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(ToXStatus(table.OpenByName("Gamma")) == rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
}

REX_TEST_CASE("ObjectTable frees a name when the last handle closes under a reference",
              "[kernel][object_table][names]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table, "Delta");
  {
    auto pin = table.Get(handle);
    REQUIRE(ToXStatus(table.Reference(pin)) == rex::kernel::X_STATUS_SUCCESS);
  }
  REQUIRE(ToXStatus(table.Close(handle)) == rex::kernel::X_STATUS_SUCCESS);
  CHECK(ToXStatus(table.OpenByName("Delta")) == rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
}

REX_TEST_CASE("ObjectTable All returns one pin per object of the type", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE a = AddEvent(table);
  AddEvent(table);
  REQUIRE(table.Duplicate(a).has_value());
  REQUIRE(table.Emplace<SemaphoreObject>(AddOptions{}, 1, 2).has_value());
  CHECK(table.All<EventObject>().size() == 2);
  CHECK(table.All<SemaphoreObject>().size() == 1);
  CHECK(table.GetAll().size() == 3);
}

REX_TEST_CASE("ObjectTable Reset closes everything", "[kernel][object_table]") {
  ObjectTable table(nullptr);
  const rex::kernel::X_HANDLE handle = AddEvent(table);
  table.Reset();
  CHECK_FALSE(table.Get(handle));
}

REX_TEST_CASE("ObjectTable BlockMap handles growth, collisions, and backward-shift erasures",
              "[kernel][object_table]") {
  ObjectTable table(nullptr);
  constexpr int kCount = 512;
  std::vector<X_HANDLE> handles;
  handles.reserve(kCount);
  for (int i = 0; i < kCount; ++i) {
    const rex::u32 addr = 0x82000000u + static_cast<rex::u32>(i * 0x20);
    auto added = table.Emplace<EventObject>(AddOptions{{}, rex::kernel::ObjectBlock{addr}}, true, false);
    REQUIRE(added.has_value());
    handles.push_back(*added);
  }
  // Remove every odd entry to trigger backward-shift deletions across probe chains.
  for (int i = 1; i < kCount; i += 2) {
    REQUIRE(ToXStatus(table.Close(handles[i])) == rex::kernel::X_STATUS_SUCCESS);
  }
  for (int i = 0; i < kCount; ++i) {
    const rex::u32 addr = 0x82000000u + static_cast<rex::u32>(i * 0x20);
    auto pin = table.GetByAddress(addr);
    if (i % 2 == 0) {
      REQUIRE(pin);
    } else {
      CHECK_FALSE(pin);
    }
  }
  // Re-insert odd entries at fresh addresses and verify all entries remain reachable.
  for (int i = 1; i < kCount; i += 2) {
    const rex::u32 addr = 0x83000000u + static_cast<rex::u32>(i * 0x20);
    auto added = table.Emplace<EventObject>(AddOptions{{}, rex::kernel::ObjectBlock{addr}}, false, false);
    REQUIRE(added.has_value());
    handles[i] = *added;
  }
  for (int i = 0; i < kCount; ++i) {
    const rex::u32 addr =
        (i % 2 == 0 ? 0x82000000u : 0x83000000u) + static_cast<rex::u32>(i * 0x20);
    CHECK(table.GetByAddress(addr));
  }
}

REX_TEST_CASE("ObjectTable concurrent lookups race Add, Duplicate, and Close without UAF",
              "[kernel][object_table][pin]") {
  ObjectTable table(nullptr);
  constexpr int kHotHandles = 32;
  std::vector<X_HANDLE> stable_handles;
  for (int i = 0; i < kHotHandles; ++i) {
    const rex::u32 addr = 0x84000000u + static_cast<rex::u32>(i * 0x20);
    auto added = table.Emplace<EventObject>(AddOptions{{}, rex::kernel::ObjectBlock{addr}}, true, true);
    REQUIRE(added.has_value());
    stable_handles.push_back(*added);
  }
  std::atomic<X_HANDLE> churn_handle{0};
  std::atomic<bool> stop{false};
  std::atomic<rex::u64> hits{0};

  std::vector<std::thread> reader_threads;
  reader_threads.reserve(6);
  for (int r = 0; r < 6; ++r) {
    reader_threads.emplace_back([&, r] {
      rex::u64 local_hits = 0;
      for (int i = 0; !stop.load(std::memory_order_relaxed); ++i) {
        if (auto pin = table.Get<EventObject>(stable_handles[(i + r) % kHotHandles])) {
          ++local_hits;
        }
        const rex::u32 addr = 0x84000000u + static_cast<rex::u32>(((i + r) % kHotHandles) * 0x20);
        if (auto pin = table.GetByAddress(addr)) {
          ++local_hits;
        }
        if (const X_HANDLE h = churn_handle.load(std::memory_order_acquire)) {
          if (auto pin = table.Get<EventObject>(h)) {
            (void)pin->Set();
            ++local_hits;
          }
        }
      }
      hits.fetch_add(local_hits, std::memory_order_relaxed);
    });
  }

  std::vector<std::thread> writers;
  for (int w = 0; w < 2; ++w) {
    writers.emplace_back([&, w] {
      for (int iter = 0; iter < 400; ++iter) {
        const rex::u32 addr = 0x85000000u + static_cast<rex::u32>((w * 1024 + iter) * 0x20);
        auto added =
            table.Emplace<EventObject>(AddOptions{{}, rex::kernel::ObjectBlock{addr}}, false, false);
        REQUIRE(added.has_value());
        churn_handle.store(*added, std::memory_order_release);
        auto dup = table.Duplicate(*added);
        REQUIRE(dup.has_value());
        REQUIRE(ToXStatus(table.Close(*added)) == rex::kernel::X_STATUS_SUCCESS);
        REQUIRE(ToXStatus(table.Close(*dup)) == rex::kernel::X_STATUS_SUCCESS);
      }
    });
  }

  for (auto& w : writers) w.join();
  stop.store(true, std::memory_order_relaxed);
  for (auto& r : reader_threads) r.join();

  CHECK(hits.load() > 0);
  for (X_HANDLE h : stable_handles) {
    CHECK(table.Get<EventObject>(h));
  }
}

REX_TEST_CASE("ObjectTable and EventObject fast-path throughput microbenchmark",
              "[kernel][object_table][kernel_bench]") {
  ObjectTable table(nullptr);
  constexpr int kHandles = 16;
  std::vector<X_HANDLE> handles;
  std::vector<rex::u32> addrs;
  for (int i = 0; i < kHandles; ++i) {
    const rex::u32 addr = 0x86000000u + static_cast<rex::u32>(i * 0x20);
    auto added =
        table.Emplace<EventObject>(AddOptions{{}, rex::kernel::ObjectBlock{addr}}, true, true);
    REQUIRE(added.has_value());
    handles.push_back(*added);
    addrs.push_back(addr);
  }

  constexpr int kThreads = 6;
  constexpr int kItersPerThread = 200'000;
  std::atomic<rex::u64> sink{0};
  const auto lookup_start = std::chrono::steady_clock::now();
  {
    std::vector<std::thread> lookup_threads;
    lookup_threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      lookup_threads.emplace_back([&, t] {
        rex::u64 count = 0;
        for (int i = 0; i < kItersPerThread; ++i) {
          auto pin = table.Get<EventObject>(handles[(i + t) & (kHandles - 1)]);
          count += pin ? 1u : 0u;
        }
        sink.fetch_add(count, std::memory_order_relaxed);
      });
    }
    for (auto& w : lookup_threads) w.join();
  }
  const auto lookup_end = std::chrono::steady_clock::now();
  const double lookup_ms =
      std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(lookup_end - lookup_start)
          .count();
  const double lookup_mops = (static_cast<double>(kThreads * kItersPerThread) / 1e6) / (lookup_ms / 1e3);
  CHECK(sink.load() == static_cast<rex::u64>(kThreads * kItersPerThread));

  // Uncontended EventObject::Pulse (0 waiters) & redundant Set throughput.
  auto ev_pin = table.Get<EventObject>(handles[0]);
  REQUIRE(ev_pin);
  ev_pin->Reset();
  constexpr int kPulseIters = 500'000;
  const auto p0 = std::chrono::steady_clock::now();
  rex::i64 pulse_sum = 0;
  for (int i = 0; i < kPulseIters; ++i) {
    pulse_sum += ev_pin->Pulse();
  }
  const auto p1 = std::chrono::steady_clock::now();
  const double pulse_ms =
      std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(p1 - p0).count();
  const double pulse_mops = (static_cast<double>(kPulseIters) / 1e6) / (pulse_ms / 1e3);
  CHECK(pulse_sum == kPulseIters);

  ev_pin->Set();
  const auto s0 = std::chrono::steady_clock::now();
  rex::i64 set_sum = 0;
  for (int i = 0; i < kPulseIters; ++i) {
    set_sum += ev_pin->Set();
  }
  const auto s1 = std::chrono::steady_clock::now();
  const double set_ms =
      std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(s1 - s0).count();
  const double set_mops = (static_cast<double>(kPulseIters) / 1e6) / (set_ms / 1e3);
  CHECK(set_sum == kPulseIters);

  std::fprintf(stderr,
               "[kernel_bench] ObjectTable::Get (6T): %.2f Mops/s (%.2f ms) | "
               "Event::Pulse (0 waiters): %.2f Mops/s (%.2f ms) | "
               "Event::Set (redundant): %.2f Mops/s (%.2f ms)\n",
               lookup_mops, lookup_ms, pulse_mops, pulse_ms, set_mops, set_ms);
}
