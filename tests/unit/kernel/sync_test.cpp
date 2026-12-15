/**
 * @file        tests/unit/kernel/sync_test.cpp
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
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include <rex/kernel/types/thread.h>
#include <rex/kernel/xboxkrnl.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/platform/sync.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_table.h>
#include <rex/settings_registry.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"
#include "kernel/kernel_fixture.h"
#include "elapsed.h"

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::SystemTime;

namespace {
constexpr u32 kInvalidHandle = rex::kernel::X_STATUS_INVALID_HANDLE;
constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;
u32 Poll(Caller& c) {
  return c.AllocQuad(0);
}
}  // namespace

REX_TEST_CASE("semaphores: create release wait and limit", "[kernel][semaphores]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 previous = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateSemaphore", {handle_ptr, 0, 1, 2}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, previous}) == 0);
    CHECK(c.Load32(previous) == 1);
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, previous}) ==
          rex::kernel::X_STATUS_SEMAPHORE_LIMIT_EXCEEDED);
    CHECK(c.Kernel("NtReleaseSemaphore", {0xF8001230, 1, previous}) == kInvalidHandle);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("semaphores: guest KSEMAPHORE", "[kernel][semaphores][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 sem = c.Alloc(0x14);
    c.Kernel("KeInitializeSemaphore", {sem, 1, 3});
    CHECK(c.Kernel("KeWaitForSingleObject", {sem, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {sem, 0, 0, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("KeReleaseSemaphore", {sem, 0, 2, 0}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {sem, 0, 0, 0, Poll(c)}) == 0);
  });
}

REX_TEST_CASE("read/write locks: an exclusive release wakes a waiting writer",
              "[kernel][read_write_locks]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    // X_ERWLOCK: lock_count at 0, writers_waiting_count at 4.
    const u32 lock = c.Alloc(0x38);
    c.Kernel("ExInitializeReadWriteLock", {lock});
    c.Kernel("ExAcquireReadWriteLockExclusive", {lock});
    auto acquired = std::make_shared<std::atomic<bool>>(false);
    const u32 writer = c.Spawn([lock, acquired](Caller& o) {
      o.Kernel("ExAcquireReadWriteLockExclusive", {lock});
      acquired->store(true);
      o.Kernel("ExReleaseReadWriteLock", {lock});
    });
    const u32 one_ms = c.AllocQuad(-10000);
    for (int i = 0; i < 5000 && c.Load32(lock + 4) == 0; ++i) {
      c.Kernel("KeDelayExecutionThread", {1, 0, one_ms});
    }
    REQUIRE(c.Load32(lock + 4) == 1);
    CHECK_FALSE(acquired->load());
    c.Kernel("ExReleaseReadWriteLock", {lock});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {writer, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(acquired->load());
    CHECK(c.Load32(lock) == 0xFFFFFFFF);
    c.Kernel("NtClose", {writer});
  });
}

REX_TEST_CASE("mutants: recursive ownership and release", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateMutant", {handle_ptr, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {handle, 0}) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {handle, 0}) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {handle, 0}) == rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    CHECK(c.Kernel("NtReleaseMutant", {0xF8001230, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("mutants: another thread cannot take an owned mutant", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateMutant", {handle_ptr, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    auto other_result = std::make_shared<std::promise<u32>>();
    auto other_done = other_result->get_future();
    const u32 other = c.Spawn([handle, other_result](Caller& o) {
      other_result->set_value(
          o.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, o.AllocQuad(-10000)}));
    });
    CHECK(other_done.get() == kTimeout);
    CHECK(c.Kernel("NtReleaseMutant", {handle, 0}) == 0);
    c.Kernel("NtClose", {other});
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("timers: create set wait cancel", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), 0, 1, 0, 0, 0, 0}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-5000000)}) == 0);
    CHECK(c.Kernel("NtCancelTimer", {handle, 0}) == 0);
    CHECK(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), 0, 1, 0, 1, 0, 0}) ==
          rex::kernel::X_STATUS_TIMER_RESUME_IGNORED);
    CHECK(c.Kernel("NtSetTimerEx", {0xF8001230, c.AllocQuad(-100000), 0, 1, 0, 0, 0, 0}) ==
          kInvalidHandle);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("timers: completion routine runs as an APC on the setting thread",
              "[kernel][timers][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    static std::atomic<u32> g_routine_calls;
    g_routine_calls = 0;
    auto* dispatcher = StateOf(c.GetRuntime()).GetFunctionDispatcher();
    const u32 routine = dispatcher->AllocateThunk(
        +[](PPCContext& ctx, u8*) {
          ++g_routine_calls;
          ctx.r3.u64 = 0;
        },
        0);
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), routine, 1, 0, 0, 0, 0}) ==
                 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 event_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {c.Load32(event_ptr), 1, 1, c.AllocQuad(-5000000)}) ==
          rex::kernel::X_STATUS_USER_APC);
    CHECK(g_routine_calls == 1);
    c.Kernel("NtClose", {handle});
    c.Kernel("NtClose", {c.Load32(event_ptr)});
  });
}

namespace {

u32 WaitObject(Caller& c, u32 object, i64 timeout) {
  return c.Kernel("KeWaitForSingleObject", {object, 0, 0, 0, c.AllocQuad(timeout)});
}

u32 WaitAll(Caller& c, std::initializer_list<u32> objects, i64 timeout) {
  const u32 array = c.Alloc(static_cast<u32>(objects.size() * 4));
  u32 offset = 0;
  for (const u32 object : objects) {
    c.Store32(array + offset, object);
    offset += 4;
  }
  return c.Kernel("KeWaitForMultipleObjects",
                  {static_cast<u32>(objects.size()), array, 0, 0, 1, 0, c.AllocQuad(timeout), 0});
}

}  // namespace

REX_TEST_CASE("mutants: a Ke mutant initialized with an owner is owned by the caller",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    CHECK(c.Load32(mutant + 4) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    CHECK(c.Load32(mutant + 4) == 1);
  });
}

REX_TEST_CASE("mutants: a Ke mutant counts recursive acquisitions", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0xFFFFFFFF);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE("mutants: a Ke mutant release by a thread that does not own it fails",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    const u32 thread = c.Spawn([mutant](Caller& o) {
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) ==
            rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE("mutants: a wait all takes the Ke mutant only when every object is signaled",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const u32 thread = c.Spawn([mutant, event](Caller& o) {
      CHECK(WaitAll(o, {mutant, event}, -500000) == kTimeout);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) ==
            rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
      o.Kernel("KeSetEvent", {event, 0, 0});
      CHECK(WaitAll(o, {mutant, event}, -10000000) == 0);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
  });
}

REX_TEST_CASE("mutants: a Ke mutant release hands ownership to 1 waiter", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    auto acquired = std::make_shared<std::atomic<int>>(0);
    auto waiter = [mutant, acquired](Caller& o) {
      CHECK(WaitObject(o, mutant, -50000000) == 0);
      ++*acquired;
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    };
    const u32 first = c.Spawn(waiter);
    const u32 second = c.Spawn(waiter);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(acquired->load() == 1);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {first, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {second, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(acquired->load() == 2);
    c.Kernel("NtClose", {first});
    c.Kernel("NtClose", {second});
  });
}

REX_TEST_CASE("events: KeInitializeEvent on an initialized event reuses its object",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 1});
    auto& table = c.GetRuntime().GetObjectTable();
    const auto registered = table.GetByAddress(event);
    REQUIRE(registered);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const auto again = table.GetByAddress(event);
    REQUIRE(again);
    CHECK(&again.GetKernelObject() == &registered.GetKernelObject());
    CHECK(c.Load32(event + 8) == event + 8);
    CHECK(c.Load32(event + 0xC) == event + 8);
    CHECK(WaitObject(c, event, 0) == kTimeout);
  });
}

namespace {

std::atomic<int> g_timer_dpc_runs{0};
std::atomic<u64> g_timer_dpc_time{0};

void TimerDPC(PPCContext& ctx, u8*) {
  g_timer_dpc_time = (static_cast<u64>(ctx.r6.u32) << 32) | ctx.r5.u32;
  ++g_timer_dpc_runs;
  ctx.r3.u64 = 0;
}

u32 KeTimer(Caller& c, u32 type) {
  const u32 timer = c.Alloc(0x28);
  c.Kernel("KeInitializeTimerEx", {timer, type, 0});
  return timer;
}

u32 WaitTimer(Caller& c, u32 timer, i64 timeout) {
  return c.Kernel("KeWaitForSingleObject", {timer, 0, 0, 0, c.AllocQuad(timeout)});
}

}  // namespace

REX_TEST_CASE("timers: a notification Ke timer stays signaled", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 0);
    CHECK(c.Load8(timer) == 8);
    CHECK(WaitTimer(c, timer, 0) == kTimeout);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000), 0, 0}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
    CHECK(WaitTimer(c, timer, 0) == 0);
    CHECK(c.Load8(timer + 3) == 0);
  });
}

REX_TEST_CASE("timers: a synchronization Ke timer resets on a satisfied wait", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 1);
    CHECK(c.Load8(timer) == 9);
    CHECK(c.Kernel("KeSetTimer", {timer, static_cast<u64>(-100000), 0}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
    CHECK(WaitTimer(c, timer, 0) == kTimeout);
  });
}

REX_TEST_CASE("timers: KeSetTimerEx replaces a set timer and KeCancelTimer reports it",
              "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 0);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000000), 0, 0}) == 0);
    const u32 dpc = c.Alloc(0x20);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-200000000), 40, dpc}) == 1);
    CHECK(c.Load32(timer + 0x14) == static_cast<u32>(static_cast<u64>(-200000000)));
    CHECK(c.Load32(timer + 0x20) == dpc);
    CHECK(c.Load32(timer + 0x24) == 40);
    CHECK(c.Kernel("KeCancelTimer", {timer}) == 1);
    CHECK(c.Kernel("KeCancelTimer", {timer}) == 0);
    CHECK(WaitTimer(c, timer, -500000) == kTimeout);
  });
}

REX_TEST_CASE("timers: a Ke timer queues its DPC with the expiry time", "[kernel][timers][dpc]") {
  g_timer_dpc_runs = 0;
  g_timer_dpc_time = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&TimerDPC, 0);
    const u32 dpc = c.Alloc(0x20);
    c.Kernel("KeInitializeDpc", {dpc, routine, 0});
    const u32 timer = KeTimer(c, 0);
    const u64 before = SystemTime(c);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000), 0, dpc}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
    for (int i = 0; i < 200 && g_timer_dpc_runs == 0; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(g_timer_dpc_runs == 1);
    CHECK(g_timer_dpc_time >= before);
    CHECK(g_timer_dpc_time <= SystemTime(c));
  });
}

REX_TEST_CASE("timers: a periodic Ke timer rearms until canceled", "[kernel][timers][dpc]") {
  g_timer_dpc_runs = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&TimerDPC, 0);
    const u32 dpc = c.Alloc(0x20);
    c.Kernel("KeInitializeDpc", {dpc, routine, 0});
    const u32 timer = KeTimer(c, 1);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000), 20, dpc}) == 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (g_timer_dpc_runs < 3 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(c.Kernel("KeCancelTimer", {timer}) == 1);
    CHECK(g_timer_dpc_runs >= 3);
  });
}

REX_TEST_CASE("interrupts: connect, double connect and disconnect", "[kernel][interrupts]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 interrupt = c.Alloc(0x14);
    c.Kernel("KeInitializeInterrupt", {interrupt, 0x82000000, 0x1234, 0x1C, 0x1D, 1, 2});
    CHECK(c.Load32(interrupt) == 0x82000000);
    CHECK(c.Load32(interrupt + 4) == 0x1234);
    CHECK(c.Load32(interrupt + 0xC) == 0);
    CHECK(c.Load8(interrupt + 0x10) == 0x1C);
    CHECK(c.Load8(interrupt + 0x11) == 0x1D);
    CHECK(c.Load8(interrupt + 0x12) == 0x02);
    CHECK(c.Load8(interrupt + 0x13) == 2);
    CHECK(c.Kernel("KeConnectInterrupt", {interrupt}) == 1);
    CHECK(c.Load8(interrupt + 0x12) == 0x03);
    CHECK(c.Kernel("KeConnectInterrupt", {interrupt}) == 0);
    CHECK(c.Kernel("KeDisconnectInterrupt", {interrupt}) == 1);
    CHECK(c.Kernel("KeDisconnectInterrupt", {interrupt}) == 0);
    CHECK(c.Load8(interrupt + 0x12) == 0x02);
  });
}

REX_TEST_CASE("interrupts: KeQueryInterruptTime grows in 100 ns units", "[kernel][interrupts]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    c.Kernel("KeQueryInterruptTime");
    const u64 first = c.GetContext().r3.u64;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    c.Kernel("KeQueryInterruptTime");
    const u64 second = c.GetContext().r3.u64;
    CHECK(second - first >= 300000);
    CHECK(second - first < 50000000);
  });
}

REX_TEST_CASE("timers: a Ke timer with an absolute due time of 0 expires at once",
              "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 0);
    CHECK(c.Kernel("KeSetTimer", {timer, 0, 0}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
  });
}

REX_TEST_CASE("mutants: a Ke mutant abandoned by its owner is released by the next owner",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    const u32 thread =
        c.Spawn([mutant](Caller& o) { CHECK(WaitObject(o, mutant, -10000000) == 0); });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(WaitObject(c, mutant, -10000000) == rex::kernel::X_STATUS_ABANDONED_WAIT_0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE(
    "mutants: a Ke mutant abandoned by a release from its owner is free and reports it once",
    "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 1, 0}) == 0xFFFFFFFF);
    CHECK(c.Load32(mutant + 4) == 1);
    CHECK(c.Load32(mutant + 0x18) == 0);
    CHECK(c.Load8(mutant + 0x1C) == 1);
    const u32 thread = c.Spawn([mutant](Caller& o) {
      CHECK(WaitObject(o, mutant, -10000000) == rex::kernel::X_STATUS_ABANDONED_WAIT_0);
      CHECK(o.Load8(mutant + 0x1C) == 0);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
      CHECK(WaitObject(o, mutant, -10000000) == 0);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
  });
}

REX_TEST_CASE("mutants: a Ke mutant abandon by a thread that does not own it fails",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    const u32 thread = c.Spawn([mutant](Caller& o) {
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 1, 0}) ==
            rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(c.Load32(mutant + 4) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE("timers: a timer type other than 0 or 1 fails and creates no handle",
              "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    c.Store32(handle_ptr, 0x1234);
    CHECK(c.Kernel("NtCreateTimer", {handle_ptr, 0, 2}) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0xFFFFFFFF}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Load32(handle_ptr) == 0x1234);
    CHECK(c.Kernel("NtCreateTimer", {handle_ptr, 0, 1}) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
  });
}

REX_TEST_CASE("A title initialized semaphore with a limit above the int range works",
              "[kernel][semaphore]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 semaphore = c.Alloc(0x14);
    c.Kernel("KeInitializeSemaphore", {semaphore, 0, 0x80000000});
    CHECK(c.Kernel("KeReleaseSemaphore", {semaphore, 0, 1, 0}) == 0);
    CHECK(c.Kernel("KeReleaseSemaphore", {semaphore, 0, 1, 0}) == 1);
  });
}

using rex::u32;

REX_TEST_CASE(
    "InterlockedPushEntrySList returns the old head and Pop returns entries last in first out",
    "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 header = c.Alloc(8);
    const u32 first = c.Alloc(8);
    const u32 second = c.Alloc(8);
    const u32 third = c.Alloc(8);
    CHECK(c.Kernel("InterlockedPushEntrySList", {header, first}) == 0);
    CHECK(c.Kernel("InterlockedPushEntrySList", {header, second}) == first);
    CHECK(c.Kernel("InterlockedPushEntrySList", {header, third}) == second);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == third);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == second);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == first);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == 0);
  });
}

REX_TEST_CASE("InterlockedFlushSList returns the head and empties the list",
              "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 header = c.Alloc(8);
    const u32 first = c.Alloc(8);
    const u32 second = c.Alloc(8);
    c.Kernel("InterlockedPushEntrySList", {header, first});
    c.Kernel("InterlockedPushEntrySList", {header, second});
    CHECK(c.Kernel("InterlockedFlushSList", {header}) == second);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == 0);
  });
}

REX_TEST_CASE("A critical section counts recursion and excludes another thread",
              "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    CHECK(c.Kernel("RtlTryEnterCriticalSection", {section}) == 1);

    auto other = std::make_shared<std::atomic<int>>(-1);
    const u32 thread = c.Spawn([section, other](Caller& t) {
      other->store(static_cast<int>(t.Kernel("RtlTryEnterCriticalSection", {section})));
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(other->load() == 0);

    for (int i = 0; i < 3; ++i) {
      c.Kernel("RtlLeaveCriticalSection", {section});
    }
    CHECK(c.Kernel("RtlTryEnterCriticalSection", {section}) == 1);
    c.Kernel("RtlLeaveCriticalSection", {section});
  });
}

REX_EXTERN(__imp__RtlEnterCriticalSection);
REX_EXTERN(__imp__RtlTryEnterCriticalSection);
REX_EXTERN(__imp__RtlLeaveCriticalSection);
REX_EXTERN(__imp__KeTlsGetValue);
REX_EXTERN(__imp__KeTlsSetValue);
REX_EXTERN(__imp__KeGetCurrentProcessType);
REX_EXTERN(__imp__KfAcquireSpinLock);
REX_EXTERN(__imp__KfReleaseSpinLock);
REX_EXTERN(__imp__KeAcquireSpinLockAtRaisedIrql);
REX_EXTERN(__imp__KeReleaseSpinLockFromRaisedIrql);
REX_EXTERN(__imp__KeEnterCriticalRegion);
REX_EXTERN(__imp__KeLeaveCriticalRegion);

namespace critical_section_tests {

using Export = void (*)(PPCContext&, u8*);

// Calls an export through its symbol, skipping the by-name lookup of Caller::Kernel.
u32 Call(Caller& c, Export fn, u32 r3 = 0, u32 r4 = 0) {
  c.GetContext().r3.u64 = r3;
  c.GetContext().r4.u64 = r4;
  fn(c.GetContext(), c.GetBase());
  return c.GetContext().r3.u32;
}

struct Section {
  i32 lock_count;
  i32 recursion_count;
  u32 owning_thread;
  bool operator==(const Section&) const = default;
};

Section Read(Caller& c, u32 cs) {
  return {static_cast<i32>(c.Load32(cs + 16)), static_cast<i32>(c.Load32(cs + 20)),
          c.Load32(cs + 24)};
}

u32 Self() {
  return rex::kernel::KernelThread::GetCallingThread()->GetGuestObject();
}

// rex::test::Join waits 5 seconds; contended runs on a loaded machine can take longer.
void JoinLong(Caller& c, u32 thread) {
  CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-600000000)}) == 0);
  c.Kernel("NtClose", {thread});
}

REX_TEST_CASE("A critical section keeps exclusion and its counts under contention",
              "[kernel][interlocked]") {
  for (const u32 spin_count : {0u, 4000u}) {
    KernelFixture fixture;
    fixture.RunOnGuestThread([spin_count](Caller& c) {
      constexpr int kThreads = 4;
      constexpr int kIterations = 20000;
      const u32 section = c.Alloc(28);
      const u32 counter = c.Alloc(4);
      c.Kernel("RtlInitializeCriticalSectionAndSpinCount", {section, spin_count});
      auto inside = std::make_shared<std::atomic<int>>(0);
      auto violations = std::make_shared<std::atomic<int>>(0);
      std::vector<u32> threads;
      for (int t = 0; t < kThreads; ++t) {
        threads.push_back(c.Spawn([=](Caller& w) {
          for (int i = 0; i < kIterations; ++i) {
            if (i % 8 == 0) {
              while (!Call(w, __imp__RtlTryEnterCriticalSection, section)) {
                std::this_thread::yield();
              }
            } else {
              Call(w, __imp__RtlEnterCriticalSection, section);
            }
            if (inside->fetch_add(1) != 0) {
              violations->fetch_add(1);
            }
            Call(w, __imp__RtlEnterCriticalSection, section);
            if (Read(w, section).recursion_count != 2 || Read(w, section).owning_thread != Self()) {
              violations->fetch_add(1);
            }
            w.Store32(counter, w.Load32(counter) + 1);
            Call(w, __imp__RtlLeaveCriticalSection, section);
            inside->fetch_sub(1);
            Call(w, __imp__RtlLeaveCriticalSection, section);
          }
        }));
      }
      for (const u32 thread : threads) {
        JoinLong(c, thread);
      }
      CHECK(violations->load() == 0);
      CHECK(c.Load32(counter) == kThreads * kIterations);
      CHECK(Read(c, section) == Section{-1, 0, 0});
    });
  }
}

REX_TEST_CASE("A critical section tracks recursion, rejects try-enter and wakes a waiter",
              "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    const u32 self = Self();

    Call(c, __imp__RtlEnterCriticalSection, section);
    Call(c, __imp__RtlEnterCriticalSection, section);
    CHECK(Call(c, __imp__RtlTryEnterCriticalSection, section) == 1);
    CHECK(Read(c, section) == Section{2, 3, self});

    auto tried = std::make_shared<std::atomic<u32>>(99);
    JoinLong(c, c.Spawn([=](Caller& t) {
      tried->store(Call(t, __imp__RtlTryEnterCriticalSection, section));
    }));
    CHECK(tried->load() == 0);
    CHECK(Read(c, section) == Section{2, 3, self});

    Call(c, __imp__RtlLeaveCriticalSection, section);
    CHECK(Read(c, section) == Section{1, 2, self});

    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto owner_seen = std::make_shared<std::atomic<u32>>(0);
    auto waiter_thread = std::make_shared<std::atomic<u32>>(0);
    const u32 waiter = c.Spawn([=](Caller& t) {
      waiter_thread->store(Self());
      Call(t, __imp__RtlEnterCriticalSection, section);
      owner_seen->store(Read(t, section).owning_thread);
      entered->store(true);
      Call(t, __imp__RtlLeaveCriticalSection, section);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (Read(c, section).lock_count != 2 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    CHECK(Read(c, section) == Section{2, 2, self});

    Call(c, __imp__RtlLeaveCriticalSection, section);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(entered->load());
    CHECK(Read(c, section) == Section{1, 1, self});

    Call(c, __imp__RtlLeaveCriticalSection, section);
    JoinLong(c, waiter);
    CHECK(entered->load());
    CHECK(owner_seen->load() == waiter_thread->load());
    CHECK(Read(c, section) == Section{-1, 0, 0});
  });
}

// Prints ns per call of the hot exports. Timings are reported, not asserted.
REX_TEST_CASE("Hot RTL and threading exports benchmark", "[kernel][rtl_bench]") {
  constexpr int kCalls = 1000000;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto& state = StateOf(c.GetRuntime());
    auto* process = state.GetAddressSpace()->TranslateVirtual<rex::kernel::X_KPROCESS*>(
        state.GetTitleProcess());
    process->tls_slot_size = 4 * 32;
    process->tls_slot_bitmap[0] = ~0u;
  });
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 section = c.Alloc(28);
    const u32 spin_lock = c.Alloc(4);
    c.Kernel("RtlInitializeCriticalSection", {section});
    const u32 slot = c.Kernel("KeTlsAlloc");
    REQUIRE(slot != 0xFFFFFFFF);
    Call(c, __imp__KeTlsSetValue, slot, 0x1234);

    auto bench = [](const char* name, int calls_per_iteration, auto&& body) {
      const auto start = std::chrono::steady_clock::now();
      for (int i = 0; i < kCalls; ++i) {
        body();
      }
      const double ns =
          std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start)
              .count();
      std::printf("rtl_bench %-44s %7.2f ns/call\n", name, ns / kCalls / calls_per_iteration);
    };
    bench("RtlEnter+RtlLeaveCriticalSection", 2, [&] {
      Call(c, __imp__RtlEnterCriticalSection, section);
      Call(c, __imp__RtlLeaveCriticalSection, section);
    });
    Call(c, __imp__RtlEnterCriticalSection, section);
    bench("RtlEnter+RtlLeaveCriticalSection recursive", 2, [&] {
      Call(c, __imp__RtlEnterCriticalSection, section);
      Call(c, __imp__RtlLeaveCriticalSection, section);
    });
    Call(c, __imp__RtlLeaveCriticalSection, section);
    bench("RtlTryEnter+RtlLeaveCriticalSection", 2, [&] {
      Call(c, __imp__RtlTryEnterCriticalSection, section);
      Call(c, __imp__RtlLeaveCriticalSection, section);
    });
    u32 sink = 0;
    bench("KeTlsGetValue", 1, [&] { sink += Call(c, __imp__KeTlsGetValue, slot); });
    bench("KeTlsSetValue", 1, [&] { Call(c, __imp__KeTlsSetValue, slot, 0x1234); });
    bench("KeGetCurrentProcessType", 1, [&] { sink += Call(c, __imp__KeGetCurrentProcessType); });
    bench("KfAcquire+KfReleaseSpinLock", 2, [&] {
      const u32 irql = Call(c, __imp__KfAcquireSpinLock, spin_lock);
      Call(c, __imp__KfReleaseSpinLock, spin_lock, irql);
    });
    bench("KeAcquireAtRaisedIrql+KeReleaseFromRaisedIrql", 2, [&] {
      Call(c, __imp__KeAcquireSpinLockAtRaisedIrql, spin_lock);
      Call(c, __imp__KeReleaseSpinLockFromRaisedIrql, spin_lock);
    });
    bench("KeEnter+KeLeaveCriticalRegion", 2, [&] {
      Call(c, __imp__KeEnterCriticalRegion);
      Call(c, __imp__KeLeaveCriticalRegion);
    });
    CHECK(sink == kCalls * 0x1234u + Call(c, __imp__KeGetCurrentProcessType) * u32(kCalls));
    CHECK(Read(c, section) == Section{-1, 0, 0});
    CHECK(c.Load32(spin_lock) == 0);
  });
}

}  // namespace critical_section_tests

namespace wait_tests {

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::SystemTime;

namespace {

using rex::test::MillisSince;

constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;
constexpr i64 kTicksPerMs = 10000;

u32 Event(Caller& c, u32 initial_state) {
  const u32 handle = c.Alloc(4);
  CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle, 0, 0, initial_state}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(handle);
}

}  // namespace

REX_TEST_CASE("waits: an absolute deadline in the past times out at once", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = Event(c, 0);
    const u32 deadline = c.AllocQuad(static_cast<i64>(SystemTime(c)) - 1000 * kTicksPerMs);
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, deadline}) == kTimeout);
    CHECK(MillisSince(start) < 500);
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: an absolute deadline of now times out at once", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = Event(c, 0);
    const u32 deadline = c.AllocQuad(static_cast<i64>(SystemTime(c)));
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, deadline}) == kTimeout);
    CHECK(MillisSince(start) < 500);
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: an absolute deadline in the future waits until it", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = Event(c, 0);
    const u32 deadline = c.AllocQuad(static_cast<i64>(SystemTime(c)) + 100 * kTicksPerMs);
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, deadline}) == kTimeout);
    const i64 elapsed = MillisSince(start);
    CHECK(elapsed >= 80);
    CHECK(elapsed < 2000);
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: KeDelayExecutionThread honors an absolute deadline", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("KeDelayExecutionThread",
                   {1, 0, c.AllocQuad(static_cast<i64>(SystemTime(c)) + 100 * kTicksPerMs)}) == 0);
    i64 elapsed = MillisSince(start);
    CHECK(elapsed >= 80);
    CHECK(elapsed < 2000);
    start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("KeDelayExecutionThread",
                   {1, 0, c.AllocQuad(static_cast<i64>(SystemTime(c)) - 100 * kTicksPerMs)}) == 0);
    CHECK(MillisSince(start) < 500);
  });
}

REX_TEST_CASE("waits: NetDll_WSAWaitForMultipleEvents waits its millisecond timeout",
              "[kernel][waits][net]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 unsignaled = Event(c, 0);
    const u32 signaled = Event(c, 1);
    const u32 events = c.Alloc(4);
    c.Store32(events, unsignaled);
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.XAM("NetDll_WSAWaitForMultipleEvents", {1, events, 0, 100, 0}) == kTimeout);
    const i64 elapsed = MillisSince(start);
    CHECK(elapsed >= 80);
    CHECK(elapsed < 2000);
    c.Store32(events, signaled);
    CHECK(c.XAM("NetDll_WSAWaitForMultipleEvents", {1, events, 0, 100, 0}) == 0);
    c.Kernel("NtClose", {unsignaled});
    c.Kernel("NtClose", {signaled});
  });
}

}  // namespace wait_tests

namespace events_tests {

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kInvalidHandle = rex::kernel::X_STATUS_INVALID_HANDLE;
constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;
u32 Poll(Caller& c) {
  return c.AllocQuad(0);
}
}  // namespace

REX_TEST_CASE("events: manual reset create set wait clear", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECKED_ELSE(handle != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    const u32 previous = c.Alloc(4);
    CHECK(c.Kernel("NtSetEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 1);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtClearEvent", {handle}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("events: auto reset is consumed by one wait", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("events: query reports type and state", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 out = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 manual = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtQueryEvent", {manual, out}) == 0);
    CHECK(c.Load32(out + 4) == 1);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 sync = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtQueryEvent", {sync, out}) == 0);
    CHECK(c.Load32(out + 4) == 0);
    CHECK(c.Kernel("NtQueryEvent", {0xF8001230, out}) == kInvalidHandle);
    c.Kernel("NtClose", {manual});
    c.Kernel("NtClose", {sync});
  });
}

REX_TEST_CASE("events: pulse and invalid handles", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 previous = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtPulseEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 1);
    CHECK(c.Kernel("NtSetEvent", {0, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtSetEvent", {0xF8001230, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtClearEvent", {0xF8001230}) == kInvalidHandle);
    CHECK(c.Kernel("NtPulseEvent", {0xF8001230, 0}) == kInvalidHandle);
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("events: guest KEVENT initialized and lazily created", "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 initialized = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {initialized, 1, 1});
    CHECK(c.Load32(initialized + 8) == initialized + 8);
    CHECK(c.Load32(initialized + 12) == initialized + 8);
    CHECK(c.Kernel("KeWaitForSingleObject", {initialized, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {initialized, 0, 0, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("KeSetEvent", {initialized, 0, 0}) == 1);
    CHECK(c.Kernel("KeWaitForSingleObject", {initialized, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeResetEvent", {initialized}) == 1);

    const u32 inlined = c.Alloc(0x10);
    c.Store32(inlined, 0x01000000);
    c.Store32(inlined + 4, 1);
    CHECK(c.Kernel("KeWaitForSingleObject", {inlined, 0, 0, 0, Poll(c)}) == 0);
    c.Kernel("KeSetEvent", {inlined, 0, 0});
    CHECK(c.Kernel("KeWaitForSingleObject", {inlined, 0, 0, 0, Poll(c)}) == 0);
  });
}

REX_TEST_CASE("events: a block re-initialized as a semaphore can be waited on",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 reused = c.Alloc(32);
    c.Kernel("KeInitializeEvent", {reused, 0, 0});
    c.Kernel("KeInitializeSemaphore", {reused, 1, 1});
    CHECK(c.Kernel("KeWaitForSingleObject", {reused, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {reused, 0, 0, 0, Poll(c)}) == kTimeout);
  });
}

}  // namespace events_tests

namespace reinit_tests {

using rex::u32;

u32 CreateNt(Caller& c, const char* name, u64 first = 0, u64 second = 0, u64 third = 0) {
  const u32 handle_ptr = c.Alloc(4);
  CHECKED_ELSE(c.Kernel(name, {handle_ptr, first, second, third}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(handle_ptr);
}

u32 BodyOf(Caller& c, u32 handle) {
  const u32 object_ptr = c.Alloc(4);
  CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(object_ptr);
}

u32 WaitHandleFor(Caller& c, u32 handle, i64 timeout) {
  return c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(timeout)});
}

u32 WaitBodyFor(Caller& c, u32 body, i64 timeout) {
  return c.Kernel("KeWaitForSingleObject", {body, 0, 0, 0, c.AllocQuad(timeout)});
}

REX_TEST_CASE("NtCreateEvent gives the handle a guest body with an event header",
              "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 notification = BodyOf(c, CreateNt(c, "NtCreateEvent", 0, 0, 1));
    REQUIRE(notification != 0);
    CHECK(c.Load8(notification) == 0);
    CHECK(c.Load32(notification + 4) == 1);
    CHECK(c.Load32(notification + 8) == notification + 8);
    CHECK(c.Load32(notification + 0xC) == notification + 8);
    const u32 synchronization = BodyOf(c, CreateNt(c, "NtCreateEvent", 0, 1, 0));
    REQUIRE(synchronization != 0);
    CHECK(c.Load8(synchronization) == 1);
    CHECK(c.Load32(synchronization + 4) == 0);
  });
}

REX_TEST_CASE("NtCreateSemaphore gives the handle a guest body with a semaphore header",
              "[kernel][semaphores][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 body = BodyOf(c, CreateNt(c, "NtCreateSemaphore", 0, 2, 5));
    REQUIRE(body != 0);
    CHECK(c.Load8(body) == 5);
    CHECK(c.Load32(body + 4) == 2);
    CHECK(c.Load32(body + 0x10) == 5);
    CHECK(c.Load32(body + 8) == body + 8);
    CHECK(c.Load32(body + 0xC) == body + 8);
  });
}

REX_TEST_CASE("NtCreateMutant gives the handle a guest body with a mutant header",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 free_body = BodyOf(c, CreateNt(c, "NtCreateMutant", 0, 0));
    REQUIRE(free_body != 0);
    CHECK(c.Load8(free_body) == static_cast<u32>(rex::kernel::kDispatcherMutant));
    CHECK(c.Load32(free_body + 4) == 1);
    CHECK(c.Load32(free_body + 0x18) == 0);
    CHECK(c.Load32(free_body + 8) == free_body + 8);
    CHECK(c.Load32(free_body + 0xC) == free_body + 8);
    const u32 owned_body = BodyOf(c, CreateNt(c, "NtCreateMutant", 0, 1));
    REQUIRE(owned_body != 0);
    CHECK(c.Load8(owned_body) == static_cast<u32>(rex::kernel::kDispatcherMutant));
    CHECK(c.Load32(owned_body + 4) == 0);
    CHECK(c.Load32(owned_body + 0x18) != 0);
  });
}

REX_TEST_CASE("NtCreateTimer gives the handle a guest body with a timer header",
              "[kernel][timers][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    for (const u32 type : {0u, 1u}) {
      const u32 body = BodyOf(c, CreateNt(c, "NtCreateTimer", 0, type));
      REQUIRE(body != 0);
      CHECK(c.Load8(body) == static_cast<u32>(rex::kernel::kDispatcherManualResetTimer) + type);
      CHECK(c.Load32(body + 4) == 0);
      CHECK(c.Load32(body + 8) == body + 8);
      CHECK(c.Load32(body + 0xC) == body + 8);
    }
  });
}

REX_TEST_CASE("A thread body starts with an empty wait list", "[kernel][threads][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 thread = c.Spawn([](Caller&) {});
    const u32 body = BodyOf(c, thread);
    REQUIRE(body != 0);
    CHECK(c.Load32(body + 8) == body + 8);
    CHECK(c.Load32(body + 0xC) == body + 8);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
  });
}

REX_TEST_CASE(
    "A KeInitializeSemaphore over an NtCreateSemaphore body resets the count of the same object",
    "[kernel][semaphores][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateSemaphore", 0, 2, 2);
    const u32 body = BodyOf(c, handle);
    auto& table = c.GetRuntime().GetObjectTable();
    const auto before = table.Get(handle);
    REQUIRE(before);
    c.Kernel("KeInitializeSemaphore", {body, 0, 2});
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
    CHECK(WaitBodyFor(c, body, 0) == kTimeout);
    const auto by_body = table.GetByAddress(body);
    REQUIRE(by_body);
    CHECK(&by_body.GetKernelObject() == &before.GetKernelObject());
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, c.Alloc(4)}) == 0);
    CHECK(WaitBodyFor(c, body, 0) == 0);
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
  });
}

REX_TEST_CASE("A KeInitializeMutant over an owned NtCreateMutant body leaves it free to acquire",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateMutant", 0, 1);
    const u32 body = BodyOf(c, handle);
    c.Kernel("KeInitializeMutant", {body, 0});
    auto taken = std::make_shared<std::promise<u32>>();
    auto done = taken->get_future();
    const u32 other = c.Spawn([handle, taken](Caller& o) {
      taken->set_value(o.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, o.AllocQuad(-10000000)}));
    });
    CHECK(done.get() == 0);
    c.Kernel("NtClose", {other});
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE(
    "A KeInitializeEvent of another type over an NtCreateEvent body resets the same object",
    "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateEvent", 0, 0, 1);
    const u32 body = BodyOf(c, handle);
    auto& table = c.GetRuntime().GetObjectTable();
    const auto before = table.Get(handle);
    REQUIRE(before);
    c.Kernel("KeInitializeEvent", {body, 1, 0});
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
    CHECK(WaitBodyFor(c, body, 0) == kTimeout);
    c.Kernel("KeSetEvent", {body, 0, 0});
    CHECK(WaitHandleFor(c, handle, 0) == 0);
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
    const auto by_body = table.GetByAddress(body);
    REQUIRE(by_body);
    CHECK(&by_body.GetKernelObject() == &before.GetKernelObject());
    const auto by_handle = table.Get(handle);
    REQUIRE(by_handle);
    CHECK(&by_handle.GetKernelObject() == &before.GetKernelObject());
  });
}

REX_TEST_CASE("A KeInitializeTimerEx over an armed NtCreateTimer body never signals",
              "[kernel][timers][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateTimer");
    const u32 body = BodyOf(c, handle);
    CHECK(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), 0, 1, 0, 0, 0, 0}) == 0);
    c.Kernel("KeInitializeTimerEx", {body, 0, 0});
    CHECK(WaitHandleFor(c, handle, -3000000) == kTimeout);
    CHECK(WaitBodyFor(c, body, 0) == kTimeout);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("A thread waiting on a replaced event stays blocked and still stops on RequestStop",
              "[kernel][events][shutdown]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateEvent");
    const u32 body = BodyOf(c, handle);
    auto waiting = std::make_shared<std::atomic<bool>>(false);
    auto woken = std::make_shared<std::atomic<bool>>(false);
    const u32 thread = c.Spawn([handle, waiting, woken](Caller& t) {
      waiting->store(true);
      t.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, 0});
      woken->store(true);
    });
    while (!waiting->load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    c.Kernel("KeInitializeEvent", {body, 1, 0});
    c.Kernel("NtSetEvent", {handle, 0});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(woken->load());
    auto pin = c.GetRuntime().GetThreadRegistry().FindByHandle(thread);
    REQUIRE(pin);
    pin->RequestStop();
    CHECK(WaitHandleFor(c, thread, -50000000) == 0);
    c.Kernel("NtClose", {thread});
  });
}

struct MutantHandoff {
  std::promise<u32> handle;
  std::promise<u32> release;
  std::atomic<bool> proceed{false};
};

REX_TEST_CASE("A KeReleaseMutant by the old owner after a KeInitializeMutant is refused",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto handoff = std::make_shared<MutantHandoff>();
    auto published = handoff->handle.get_future();
    auto released = handoff->release.get_future();
    const u32 owner = c.Spawn([handoff](Caller& o) {
      const u32 handle = CreateNt(o, "NtCreateMutant", 0, 1);
      handoff->handle.set_value(handle);
      while (!handoff->proceed.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      handoff->release.set_value(o.Kernel("KeReleaseMutant", {BodyOf(o, handle), 0, 0, 0}));
    });
    const u32 handle = published.get();
    c.Kernel("KeInitializeMutant", {BodyOf(c, handle), 0});
    handoff->proceed.store(true);
    CHECK(released.get() == rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    c.Kernel("NtClose", {owner});
  });
}

REX_TEST_CASE("A waiter woken on a replaced mutant leaves the new owner in place",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto handoff = std::make_shared<MutantHandoff>();
    auto published = handoff->handle.get_future();
    const u32 owner = c.Spawn([handoff](Caller& o) {
      handoff->handle.set_value(CreateNt(o, "NtCreateMutant", 0, 1));
      while (!handoff->proceed.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
    const u32 handle = published.get();
    const u32 body = BodyOf(c, handle);
    auto waiting = std::make_shared<std::atomic<bool>>(false);
    auto woken = std::make_shared<std::atomic<bool>>(false);
    const u32 waiter = c.Spawn([handle, waiting, woken](Caller& w) {
      waiting->store(true);
      w.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, 0});
      woken->store(true);
    });
    while (!waiting->load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    c.Kernel("KeInitializeMutant", {body, 1});
    handoff->proceed.store(true);
    CHECK(WaitHandleFor(c, owner, -50000000) == 0);
    for (int i = 0; i < 1000 && !woken->load(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(woken->load());
    CHECK(c.Kernel("KeReleaseMutant", {body, 0, 0, 0}) == 0);
    c.Kernel("NtClose", {owner});
    c.Kernel("NtClose", {waiter});
  });
}

REX_TEST_CASE("KeSetEvent and NtSetEvent from other threads run safely during a reinitialization",
              "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    const u32 body = BodyOf(c, handle);
    auto stop = std::make_shared<std::atomic<bool>>(false);
    const u32 setter = c.Spawn([handle, body, stop](Caller& t) {
      while (!stop->load()) {
        t.Kernel("KeSetEvent", {body, 0, 0});
        t.Kernel("NtSetEvent", {handle, 0});
      }
    });
    const u32 poller = c.Spawn([handle, stop](Caller& t) {
      while (!stop->load()) {
        t.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, t.AllocQuad(-1000)});
        t.Kernel("NtClearEvent", {handle, 0});
      }
    });
    for (u32 i = 0; i < 500; ++i) {
      c.Kernel("KeInitializeEvent", {body, i & 1, 0});
    }
    stop->store(true);
    CHECK(WaitHandleFor(c, setter, -50000000) == 0);
    CHECK(WaitHandleFor(c, poller, -50000000) == 0);
    c.Kernel("NtClose", {setter});
    c.Kernel("NtClose", {poller});
  });
}

REX_TEST_CASE("events: NtPulseEvent clears with no waiters and wakes blocked waiters",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    // 0-waiter pulse on a signaled manual-reset event must clear it; repeated pulses stay clear.
    const u32 manual = CreateNt(c, "NtCreateEvent", 0, 0, 1);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {manual, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtPulseEvent", {manual, 0}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {manual, 1, 0, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtPulseEvent", {manual, 0}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {manual, 1, 0, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);

    // Pulse on an auto-reset event with a blocked waiter must wake it and leave the event clear.
    const u32 auto_ev = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    auto woken = std::make_shared<std::atomic<int>>(0);
    const u32 waiter = c.Spawn([auto_ev, woken](Caller& w) {
      if (w.Kernel("NtWaitForSingleObjectEx", {auto_ev, 1, 0, w.AllocQuad(-50000000)}) == 0) {
        woken->fetch_add(1);
      }
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (woken->load() == 0 && std::chrono::steady_clock::now() < deadline) {
      c.Kernel("NtPulseEvent", {auto_ev, 0});
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(WaitHandleFor(c, waiter, -50000000) == 0);
    CHECK(woken->load() == 1);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {auto_ev, 1, 0, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);

    c.Kernel("NtClose", {waiter});
    c.Kernel("NtClose", {auto_ev});
    c.Kernel("NtClose", {manual});
  });
}

REX_TEST_CASE("waits: fast-path Wait and WaitMultiple throughput on signaled and unsignaled events",
              "[kernel][events][kernel_bench]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 signaled = CreateNt(c, "NtCreateEvent", 0, 0, 1);
    const u32 unsignaled = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    const u32 handles = c.Alloc(8);
    c.Store32(handles, unsignaled);
    c.Store32(handles + 4, signaled);
    const u32 zero = c.AllocQuad(0);
    // Raw fast-path cost: a loop on a set manual-reset event is a spin, which the backoff throttles.
    const std::string backoff = (*REX_SETTINGS().Find("spin_wait.backoff"))->GetText();
    REQUIRE(REX_SETTINGS().SetText("spin_wait.backoff", "false"));

    constexpr int kIters = 50'000;
    const auto wait_start = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
      REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {signaled, 1, 0, 0}) == 0);
    }
    const auto single_end = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
      REQUIRE(c.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 1, 1, 0, zero}) == 1);
    }
    const auto multi_end = std::chrono::steady_clock::now();
    REQUIRE(REX_SETTINGS().SetText("spin_wait.backoff", backoff));
    const double single_ms =
        std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(single_end - wait_start)
            .count();
    const double multi_ms =
        std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(multi_end - single_end)
            .count();
    std::fprintf(stderr,
                 "[kernel_bench] NtWaitForSingleObjectEx (signaled): %.2f Mops/s (%.2f ms) | "
                 "NtWaitForMultipleObjectsEx (WaitAny signaled): %.2f Mops/s (%.2f ms)\n",
                 (kIters / 1e6) / (single_ms / 1e3), single_ms, (kIters / 1e6) / (multi_ms / 1e3),
                 multi_ms);

    c.Kernel("NtClose", {signaled});
    c.Kernel("NtClose", {unsignaled});
  });
}

REX_TEST_CASE("events: auto-reset ping-pong with concurrent Set never loses a wake",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 ping = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    const u32 pong = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    constexpr int kRounds = 10'000;
    auto consumer_ok = std::make_shared<std::atomic<bool>>(true);
    const u32 consumer = c.Spawn([ping, pong, consumer_ok](Caller& w) {
      const u32 timeout_5s = w.AllocQuad(-50'000'000);
      for (int i = 0; i < kRounds; ++i) {
        if (w.Kernel("NtWaitForSingleObjectEx", {ping, 1, 0, timeout_5s}) != 0) {
          consumer_ok->store(false);
          return;
        }
        w.Kernel("NtSetEvent", {pong, 0});
      }
    });
    const u32 timeout_5s = c.AllocQuad(-50'000'000);
    for (int i = 0; i < kRounds; ++i) {
      c.Kernel("NtSetEvent", {ping, 0});
      REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {pong, 1, 0, timeout_5s}) == 0);
    }
    CHECK(WaitHandleFor(c, consumer, -50'000'000) == 0);
    CHECK(consumer_ok->load());
    c.Kernel("NtClose", {consumer});
    c.Kernel("NtClose", {ping});
    c.Kernel("NtClose", {pong});

    // Also race redundant double-Set against an auto-reset consumer draining a shared queue.
    const u32 work_ev = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    auto pending = std::make_shared<std::atomic<int>>(0);
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto drained = std::make_shared<std::atomic<int>>(0);
    auto worker_ok = std::make_shared<std::atomic<bool>>(true);
    const u32 worker = c.Spawn([work_ev, pending, done, drained, worker_ok](Caller& w) {
      const u32 timeout_5s_w = w.AllocQuad(-50'000'000);
      while (true) {
        const int take = pending->exchange(0, std::memory_order_acq_rel);
        if (take > 0) {
          drained->fetch_add(take, std::memory_order_relaxed);
          continue;
        }
        if (done->load(std::memory_order_acquire)) {
          const int tail = pending->exchange(0, std::memory_order_acq_rel);
          if (tail > 0) {
            drained->fetch_add(tail, std::memory_order_relaxed);
          }
          return;
        }
        if (w.Kernel("NtWaitForSingleObjectEx", {work_ev, 1, 0, timeout_5s_w}) != 0) {
          worker_ok->store(false);
          return;
        }
      }
    });
    constexpr int kItems = 10'000;
    for (int i = 0; i < kItems; ++i) {
      pending->fetch_add(1, std::memory_order_release);
      c.Kernel("NtSetEvent", {work_ev, 0});
      if ((i & 3) == 0) {
        c.Kernel("NtSetEvent", {work_ev, 0});
      }
    }
    done->store(true, std::memory_order_release);
    c.Kernel("NtSetEvent", {work_ev, 0});
    CHECK(WaitHandleFor(c, worker, -50'000'000) == 0);
    CHECK(worker_ok->load());
    CHECK(drained->load() == kItems);
    c.Kernel("NtClose", {worker});
    c.Kernel("NtClose", {work_ev});
  });
}

REX_TEST_CASE("sync and xam hot-poll microbenchmarks (1M calls)", "[kernel][xam][sync_xam_bench]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto resolve = [](rex::kernel::ExportModule mod, std::string_view name) -> PPCFunc* {
      const auto table = rex::kernel::GetExports(mod);
      const auto it = std::ranges::find(table, name, &rex::kernel::ExportEntry::name);
      REQUIRE(it != table.end());
      REQUIRE(it->fn != nullptr);
      return it->fn;
    };
    PPCFunc* fn_ke_set = resolve(rex::kernel::ExportModule::kXboxkrnl, "KeSetEvent");
    PPCFunc* fn_nt_set = resolve(rex::kernel::ExportModule::kXboxkrnl, "NtSetEvent");
    PPCFunc* fn_nt_clear = resolve(rex::kernel::ExportModule::kXboxkrnl, "NtClearEvent");
    PPCFunc* fn_nt_wait1 = resolve(rex::kernel::ExportModule::kXboxkrnl, "NtWaitForSingleObjectEx");
    PPCFunc* fn_ke_waitm = resolve(rex::kernel::ExportModule::kXboxkrnl, "KeWaitForMultipleObjects");
    PPCFunc* fn_xnotify = resolve(rex::kernel::ExportModule::kXAM, "XNotifyGetNext");
    PPCFunc* fn_xvoice = resolve(rex::kernel::ExportModule::kXAM, "XamVoiceIsActiveProcess");
    PPCFunc* fn_xdevctx = resolve(rex::kernel::ExportModule::kXAM, "XamUserGetDeviceContext");

    const std::string backoff = (*REX_SETTINGS().Find("spin_wait.backoff"))->GetText();
    REQUIRE(REX_SETTINGS().SetText("spin_wait.backoff", "false"));

    PPCContext& ctx = c.GetContext();
    u8* base = c.GetBase();
    const u32 zero = c.AllocQuad(0);
    const u32 timeout_1s = c.AllocQuad(-10'000'000);

    // 1. KeSetEvent (redundant manual-reset) & NtClearEvent (redundant, 0 waiters and 1 waiter)
    const u32 ke_sig = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {ke_sig, 0, 1});
    const u32 nt_unsig = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    const u32 nt_unsig_waiter = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    auto waiter_started = std::make_shared<std::atomic<bool>>(false);
    const u32 blocked_waiter = c.Spawn([nt_unsig_waiter, waiter_started](Caller& w) {
      waiter_started->store(true, std::memory_order_release);
      w.Kernel("NtWaitForSingleObjectEx", {nt_unsig_waiter, 1, 0, 0});
    });
    while (!waiter_started->load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // 2. NtWaitForSingleObjectEx: manual signaled (fresh) and manual signaled (after waking waiter)
    const u32 nt_sig = CreateNt(c, "NtCreateEvent", 0, 0, 1);
    const u32 nt_sig_after_wake = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    auto wake_ready = std::make_shared<std::atomic<bool>>(false);
    const u32 wake_thread = c.Spawn([nt_sig_after_wake, wake_ready](Caller& w) {
      wake_ready->store(true, std::memory_order_release);
      w.Kernel("NtWaitForSingleObjectEx", {nt_sig_after_wake, 1, 0, 0});
    });
    while (!wake_ready->load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    c.Kernel("NtSetEvent", {nt_sig_after_wake, 0});
    CHECK(WaitHandleFor(c, wake_thread, -50'000'000) == 0);
    c.Kernel("NtClose", {wake_thread});

    // 3. Auto-reset event for uncontended Set + Wait
    const u32 nt_auto = CreateNt(c, "NtCreateEvent", 0, 1, 0);

    // 4. KeWaitForMultipleObjects (4 events)
    const u32 ke_u0 = c.Alloc(0x10);
    const u32 ke_u1 = c.Alloc(0x10);
    const u32 ke_u2 = c.Alloc(0x10);
    const u32 ke_u3 = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {ke_u0, 0, 0});
    c.Kernel("KeInitializeEvent", {ke_u1, 0, 0});
    c.Kernel("KeInitializeEvent", {ke_u2, 0, 0});
    c.Kernel("KeInitializeEvent", {ke_u3, 0, 0});
    const u32 ke_s0 = c.Alloc(0x10);
    const u32 ke_s1 = c.Alloc(0x10);
    const u32 ke_s2 = c.Alloc(0x10);
    const u32 ke_s3 = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {ke_s0, 0, 1});
    c.Kernel("KeInitializeEvent", {ke_s1, 0, 1});
    c.Kernel("KeInitializeEvent", {ke_s2, 0, 1});
    c.Kernel("KeInitializeEvent", {ke_s3, 0, 1});
    const u32 arr_any_sig = c.Alloc(16);
    c.Store32(arr_any_sig + 0, ke_u0);
    c.Store32(arr_any_sig + 4, ke_u1);
    c.Store32(arr_any_sig + 8, ke_u2);
    c.Store32(arr_any_sig + 12, ke_s3);
    const u32 arr_all_unsig = c.Alloc(16);
    c.Store32(arr_all_unsig + 0, ke_u0);
    c.Store32(arr_all_unsig + 4, ke_u1);
    c.Store32(arr_all_unsig + 8, ke_u2);
    c.Store32(arr_all_unsig + 12, ke_u3);
    const u32 arr_all_sig = c.Alloc(16);
    c.Store32(arr_all_sig + 0, ke_s0);
    c.Store32(arr_all_sig + 4, ke_s1);
    c.Store32(arr_all_sig + 8, ke_s2);
    c.Store32(arr_all_sig + 12, ke_s3);

    // 5. XNotifyGetNext empty listener
    const u32 listener = c.XAM("XamNotifyCreateListener", {~0ull, 0});
    REQUIRE(listener != 0);
    const u32 id_ptr = c.Alloc(4);
    const u32 param_ptr = c.Alloc(4);
    while (c.XAM("XNotifyGetNext", {listener, 0, id_ptr, param_ptr}) == 1) {}

    // 6. XamUserGetDeviceContext out ptr
    const u32 dev_out = c.Alloc(4);

    constexpr u32 kIters = 1'000'000;
    constexpr u32 kAutoIters = 200'000;
    auto bench = [](const char* label, u32 n, auto&& fn) {
      const auto t0 = std::chrono::steady_clock::now();
      fn();
      const auto t1 = std::chrono::steady_clock::now();
      const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      const double ns = (ms * 1e6) / n;
      const double mops = (n / 1e6) / (ms / 1e3);
      std::fprintf(stderr, "[sync_xam_bench] %-44s: %7.2f ms | %6.1f ns/op | %6.2f Mops/s\n", label,
                   ms, ns, mops);
    };

    bench("KeSetEvent (signaled)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = ke_sig;
        ctx.r4.u64 = 0;
        ctx.r5.u64 = 0;
        fn_ke_set(ctx, base);
      }
    });

    bench("NtClearEvent (unsignaled, 0 waiters)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = nt_unsig;
        fn_nt_clear(ctx, base);
      }
    });

    bench("NtClearEvent (unsignaled, 1 waiter)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = nt_unsig_waiter;
        fn_nt_clear(ctx, base);
      }
    });

    bench("NtWaitForSingleObjectEx (manual sig)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = nt_sig;
        ctx.r4.u64 = 1;
        ctx.r5.u64 = 0;
        ctx.r6.u64 = 0;
        fn_nt_wait1(ctx, base);
        if (ctx.r3.u32 != 0) FAIL("expected success");
      }
    });

    bench("NtWaitForSingleObjectEx (sig after wake)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = nt_sig_after_wake;
        ctx.r4.u64 = 1;
        ctx.r5.u64 = 0;
        ctx.r6.u64 = 0;
        fn_nt_wait1(ctx, base);
        if (ctx.r3.u32 != 0) FAIL("expected success");
      }
    });

    bench("NtSetEvent+NtWaitSingle (auto-reset pair)", kAutoIters, [&] {
      for (u32 i = 0; i < kAutoIters; ++i) {
        ctx.r3.u64 = nt_auto;
        ctx.r4.u64 = 0;
        fn_nt_set(ctx, base);
        ctx.r3.u64 = nt_auto;
        ctx.r4.u64 = 1;
        ctx.r5.u64 = 0;
        ctx.r6.u64 = timeout_1s;
        fn_nt_wait1(ctx, base);
        if (ctx.r3.u32 != 0) FAIL("expected success");
      }
    });

    bench("KeWaitForMultipleObjects (4, WaitAny sig)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = 4;
        ctx.r4.u64 = arr_any_sig;
        ctx.r5.u64 = 1;
        ctx.r6.u64 = 0;
        ctx.r7.u64 = 1;
        ctx.r8.u64 = 0;
        ctx.r9.u64 = zero;
        ctx.r10.u64 = 0;
        fn_ke_waitm(ctx, base);
        if (ctx.r3.u32 != 3) FAIL("expected index 3");
      }
    });

    bench("KeWaitForMultipleObjects (4, WaitAny poll)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = 4;
        ctx.r4.u64 = arr_all_unsig;
        ctx.r5.u64 = 1;
        ctx.r6.u64 = 0;
        ctx.r7.u64 = 1;
        ctx.r8.u64 = 0;
        ctx.r9.u64 = zero;
        ctx.r10.u64 = 0;
        fn_ke_waitm(ctx, base);
        if (ctx.r3.u32 != kTimeout) FAIL("expected timeout");
      }
    });

    bench("KeWaitForMultipleObjects (4, WaitAll sig)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = 4;
        ctx.r4.u64 = arr_all_sig;
        ctx.r5.u64 = 0;
        ctx.r6.u64 = 0;
        ctx.r7.u64 = 1;
        ctx.r8.u64 = 0;
        ctx.r9.u64 = zero;
        ctx.r10.u64 = 0;
        fn_ke_waitm(ctx, base);
        if (ctx.r3.u32 != 0) FAIL("expected success");
      }
    });

    bench("KeWaitForMultipleObjects (4, WaitAll poll)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = 4;
        ctx.r4.u64 = arr_all_unsig;
        ctx.r5.u64 = 0;
        ctx.r6.u64 = 0;
        ctx.r7.u64 = 1;
        ctx.r8.u64 = 0;
        ctx.r9.u64 = zero;
        ctx.r10.u64 = 0;
        fn_ke_waitm(ctx, base);
        if (ctx.r3.u32 != kTimeout) FAIL("expected timeout");
      }
    });

    bench("XNotifyGetNext (empty queue)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = listener;
        ctx.r4.u64 = 0;
        ctx.r5.u64 = id_ptr;
        ctx.r6.u64 = param_ptr;
        fn_xnotify(ctx, base);
        if (ctx.r3.u32 != 0) FAIL("expected empty");
      }
    });

    bench("XamVoiceIsActiveProcess", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        fn_xvoice(ctx, base);
        if (ctx.r3.u32 != 0) FAIL("expected 0");
      }
    });

    bench("XamUserGetDeviceContext (users 0..3)", kIters, [&] {
      for (u32 i = 0; i < kIters; ++i) {
        ctx.r3.u64 = i & 3u;
        ctx.r4.u64 = 0;
        ctx.r5.u64 = dev_out;
        fn_xdevctx(ctx, base);
      }
    });

    REQUIRE(REX_SETTINGS().SetText("spin_wait.backoff", backoff));

    c.Kernel("NtSetEvent", {nt_unsig_waiter, 0});
    CHECK(WaitHandleFor(c, blocked_waiter, -50'000'000) == 0);
    c.Kernel("NtClose", {blocked_waiter});
    c.Kernel("NtClose", {nt_unsig_waiter});
    c.Kernel("NtClose", {nt_unsig});
    c.Kernel("NtClose", {nt_sig});
    c.Kernel("NtClose", {nt_sig_after_wake});
    c.Kernel("NtClose", {nt_auto});
    c.Kernel("NtClose", {listener});
  });
}

REX_TEST_CASE("waits: WaitAll, WaitAny, count=1, and NotifyListener fast paths preserve exact semantics",
              "[kernel][events][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 zero = c.AllocQuad(0);
    const u32 man_sig = CreateNt(c, "NtCreateEvent", 0, 0, 1);
    const u32 man_unsig = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    const u32 auto_sig = CreateNt(c, "NtCreateEvent", 0, 1, 1);
    const u32 auto_unsig = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    const u32 sem_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateSemaphore", {sem_ptr, 0, 0, 4}) == 0);
    const u32 sem_empty = c.Load32(sem_ptr);

    // WaitAll with a signaled auto-reset event + unsignaled event and zero timeout must NOT consume
    // the auto-reset event.
    const u32 pair = c.Alloc(8);
    c.Store32(pair, auto_sig);
    c.Store32(pair + 4, man_unsig);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 0, 1, 0, zero}) == kTimeout);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {auto_sig, 1, 0, zero}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {auto_sig, 1, 0, zero}) == kTimeout);

    // WaitAll with signaled manual-reset + empty semaphore and zero timeout returns timeout.
    c.Store32(pair, man_sig);
    c.Store32(pair + 4, sem_empty);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 0, 1, 0, zero}) == kTimeout);
    // Releasing the semaphore lets WaitAll succeed.
    CHECK(c.Kernel("NtReleaseSemaphore", {sem_empty, 1, 0}) == 0);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 0, 1, 0, zero}) == 0);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 0, 1, 0, zero}) == kTimeout);

    // WaitAny with index 0 unsignaled and index 1 auto-reset signaled claims index 1 once.
    CHECK(c.Kernel("NtSetEvent", {auto_unsig, 0}) == 0);
    c.Store32(pair, man_unsig);
    c.Store32(pair + 4, auto_unsig);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 1, 1, 0, zero}) == 1);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 1, 1, 0, zero}) == kTimeout);

    // count == 1 delegation in NtWaitForMultipleObjectsEx for both WaitAny and WaitAll.
    const u32 single = c.Alloc(4);
    c.Store32(single, auto_unsig);
    CHECK(c.Kernel("NtSetEvent", {auto_unsig, 0}) == 0);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {1, single, 1, 1, 0, zero}) == 0);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {1, single, 0, 1, 0, zero}) == kTimeout);

    // NotifyListenerObject fast paths in Wait and WaitMultiple.
    const u32 listener = c.XAM("XamNotifyCreateListener", {~0ull, 0});
    REQUIRE(listener != 0);
    const u32 id_ptr = c.Alloc(4);
    const u32 param_ptr = c.Alloc(4);
    while (c.XAM("XNotifyGetNext", {listener, 0, id_ptr, param_ptr}) == 1) {}
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {listener, 1, 0, zero}) == kTimeout);
    c.Store32(pair, man_unsig);
    c.Store32(pair + 4, listener);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 1, 1, 0, zero}) == kTimeout);
    c.GetRuntime().GetNotificationBroadcaster().BroadcastNotification(0x11, 42);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {listener, 1, 0, zero}) == 0);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, pair, 1, 1, 0, zero}) == 1);
    CHECK(c.XAM("XNotifyGetNext", {listener, 0, id_ptr, param_ptr}) == 1);
    CHECK(c.Load32(id_ptr) == 0x11);
    CHECK(c.Load32(param_ptr) == 42);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {listener, 1, 0, zero}) == kTimeout);

    c.Kernel("NtClose", {listener});
    c.Kernel("NtClose", {sem_empty});
    c.Kernel("NtClose", {auto_unsig});
    c.Kernel("NtClose", {auto_sig});
    c.Kernel("NtClose", {man_unsig});
    c.Kernel("NtClose", {man_sig});
  });
}

REX_TEST_CASE("events: multi-threaded auto-reset claim never double-wakes or loses wakes",
              "[kernel][events][stress]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 work_ev = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    const u32 ack_ev = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    const u32 stop_ev = CreateNt(c, "NtCreateEvent", 0, 0, 0);

    // 4 consumers compete on WaitAny({work_ev, stop_ev}) and single-object Wait(work_ev).
    // Producer signals work_ev one token at a time and waits on ack_ev: if a single Set ever
    // woke two consumers, token_available would go negative and double_wakes would increment.
    constexpr int kTokens = 10'000;
    auto token_available = std::make_shared<std::atomic<int>>(0);
    auto consumed = std::make_shared<std::atomic<int>>(0);
    auto double_wakes = std::make_shared<std::atomic<int>>(0);
    auto waiter_err = std::make_shared<std::atomic<bool>>(false);

    auto stopping = std::make_shared<std::atomic<bool>>(false);
    std::array<u32, 4> consumers{};
    for (int idx = 0; idx < 4; ++idx) {
      consumers[idx] = c.Spawn(
          [work_ev, ack_ev, stop_ev, idx, token_available, consumed, double_wakes, waiter_err,
           stopping](Caller& w) {
            const u32 handles = w.Alloc(8);
            w.Store32(handles, work_ev);
            w.Store32(handles + 4, stop_ev);
            const u32 timeout_5s = w.AllocQuad(-50'000'000);
            const u32 timeout_50ms = w.AllocQuad(-500'000);
            while (true) {
              u32 res = 0;
              if ((idx & 1) == 0) {
                res = w.Kernel("NtWaitForSingleObjectEx", {work_ev, 1, 0, timeout_50ms});
                if (res == kTimeout) {
                  if (stopping->load(std::memory_order_acquire)) {
                    return;
                  }
                  continue;
                }
              } else {
                res = w.Kernel("NtWaitForMultipleObjectsEx", {2, handles, 1, 1, 0, timeout_5s});
                if (res == 1) {
                  return;
                }
              }
              if (res != 0) {
                waiter_err->store(true, std::memory_order_release);
                return;
              }
              const int prev = token_available->fetch_sub(1, std::memory_order_acq_rel);
              if (prev != 1) {
                double_wakes->fetch_add(1, std::memory_order_relaxed);
              }
              consumed->fetch_add(1, std::memory_order_relaxed);
              w.Kernel("NtSetEvent", {ack_ev, 0});
            }
          });
    }

    const u32 timeout_5s = c.AllocQuad(-50'000'000);
    for (int i = 0; i < kTokens; ++i) {
      token_available->store(1, std::memory_order_release);
      c.Kernel("NtSetEvent", {work_ev, 0});
      REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {ack_ev, 1, 0, timeout_5s}) == 0);
    }
    stopping->store(true, std::memory_order_release);
    c.Kernel("NtSetEvent", {stop_ev, 0});
    for (u32 h : consumers) {
      CHECK(WaitHandleFor(c, h, -50'000'000) == 0);
      c.Kernel("NtClose", {h});
    }
    CHECK_FALSE(waiter_err->load());
    CHECK(double_wakes->load() == 0);
    CHECK(consumed->load() == kTokens);

    c.Kernel("NtClose", {stop_ev});
    c.Kernel("NtClose", {ack_ev});
    c.Kernel("NtClose", {work_ev});
  });
}

REX_TEST_CASE("events: manual-reset Set after waking waiters preserves kDefSignaled under Clear/Set races",
              "[kernel][events][stress]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 ev = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    auto phase = std::make_shared<std::atomic<int>>(0);
    auto woken = std::make_shared<std::atomic<int>>(0);
    auto err = std::make_shared<std::atomic<bool>>(false);

    // 4 threads repeatedly block on manual-reset event, get woken together, then sync on barrier.
    constexpr int kRounds = 500;
    const u32 round_done = CreateNt(c, "NtCreateEvent", 0, 1, 0);
    std::array<u32, 4> threads{};
    for (int t = 0; t < 4; ++t) {
      threads[t] = c.Spawn([ev, round_done, phase, woken, err](Caller& w) {
        const u32 timeout_5s = w.AllocQuad(-50'000'000);
        for (int r = 1; r <= kRounds; ++r) {
          while (phase->load(std::memory_order_acquire) < r) {
            std::this_thread::yield();
          }
          if (w.Kernel("NtWaitForSingleObjectEx", {ev, 1, 0, timeout_5s}) != 0) {
            err->store(true, std::memory_order_release);
            return;
          }
          if (woken->fetch_add(1, std::memory_order_acq_rel) + 1 == 4) {
            w.Kernel("NtSetEvent", {round_done, 0});
          }
        }
      });
    }

    const u32 timeout_5s = c.AllocQuad(-50'000'000);
    const u32 query_out = c.Alloc(8);
    for (int r = 1; r <= kRounds; ++r) {
      woken->store(0, std::memory_order_release);
      c.Kernel("NtClearEvent", {ev});
      phase->store(r, std::memory_order_release);
      if ((r & 3) == 0) {
        std::this_thread::yield();
      }
      c.Kernel("NtSetEvent", {ev, 0});
      REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {round_done, 1, 0, timeout_5s}) == 0);
      REQUIRE(c.Kernel("NtQueryEvent", {ev, query_out}) == 0);
      CHECK(c.Load32(query_out + 4) == 1);
    }

    for (u32 h : threads) {
      CHECK(WaitHandleFor(c, h, -50'000'000) == 0);
      c.Kernel("NtClose", {h});
    }
    CHECK_FALSE(err->load());
    c.Kernel("NtClose", {round_done});
    c.Kernel("NtClose", {ev});
  });
}

}  // namespace reinit_tests
