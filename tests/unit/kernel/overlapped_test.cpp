/**
 * @file        tests/unit/kernel/overlapped_test.cpp
 * @brief       Overlapped request completion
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
#include <cstddef>
#include <thread>

#include <rex/kernel/title_runtime.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/types/io.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"

using rex::kernel::XOVERLAPPED;
using rex::test::Caller;
using rex::test::KernelFixture;

REX_TEST_CASE("Complete writes the result, the extended error and the length", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .Complete(overlapped,
                  {.result = rex::kernel::X_ERROR_SUCCESS, .extended_error = 5, .length = 64});
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, result)) == rex::kernel::X_ERROR_SUCCESS);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 64);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) == 5);
  });
}

namespace {

template <typename Ready>
void SpinUntil(Ready ready) {
  constexpr u32 kSpins = 256;
  u32 spins = 0;
  while (!ready()) {
    if (++spins == kSpins) {
      spins = 0;
      std::this_thread::yield();
    }
  }
}

}  // namespace

REX_TEST_CASE("Complete derives the extended error and the length from a failure", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .Complete(overlapped, {.result = rex::kernel::X_ERROR_NO_SUCH_USER});
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_NO_SUCH_USER);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 0xFFFFFFFF);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) ==
            rex::kernel::X_ERROR_NO_SUCH_USER);
  });
}

REX_TEST_CASE("CompleteDeferred writes an explicit length on a failure", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime()).GetOverlappedDispatcher().CompleteDeferred(overlapped, [] {
      return rex::kernel::CompletionOptions{.result = rex::kernel::X_ERROR_FUNCTION_FAILED,
                                            .length = 0};
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
               rex::kernel::X_ERROR_IO_PENDING &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_FUNCTION_FAILED);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 0);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) ==
            rex::kernel::X_ERROR_FUNCTION_FAILED);
  });
}

REX_TEST_CASE("XamGetOverlappedResult sees the event set once the result is complete", "[kernel]") {
  constexpr u32 kRounds = 20000;
  constexpr u32 kQuit = 0xFFFFFFFF;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
    const u32 event = c.Load32(handle_ptr);
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    const u32 length = c.Alloc(4);
    const u32 poll = c.AllocQuad(0);
    c.Store32(overlapped + offsetof(XOVERLAPPED, event), event);

    std::atomic<u32> go{0};
    std::atomic<u32> completed{0};
    const u32 completer = c.Spawn([&](Caller& s) {
      u32 seen = 0;
      for (;;) {
        SpinUntil([&] { return go.load(std::memory_order_acquire) != seen; });
        const u32 round = go.load(std::memory_order_acquire);
        if (round == kQuit) {
          return;
        }
        seen = round;
        s.XAM("XMsgCompleteIORequest", {overlapped, 0, 0, 8});
        completed.store(round, std::memory_order_release);
      }
    });

    u32 wrong = 0;
    u32 unset = 0;
    for (u32 round = 1; round <= kRounds; ++round) {
      c.Store32(overlapped + offsetof(XOVERLAPPED, result), rex::kernel::X_ERROR_IO_PENDING);
      c.Kernel("NtClearEvent", {event});
      go.store(round, std::memory_order_release);
      SpinUntil([&] {
        return c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) !=
               rex::kernel::X_ERROR_IO_PENDING;
      });
      if (c.XAM("XamGetOverlappedResult", {overlapped, length, 0}) != 0) {
        ++wrong;
      }
      if (c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, poll}) != 0) {
        ++unset;
      }
      while (completed.load(std::memory_order_acquire) != round) {
        std::this_thread::yield();
      }
    }
    go.store(kQuit, std::memory_order_release);
    Join(c, completer);
    CHECK(wrong == 0);
    CHECK(unset == 0);
  });
}

REX_TEST_CASE("Starting a deferred call clears the caller's event", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    // A manual-reset event still set from the OVERLAPPED's previous call.
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0);
    const u32 event = c.Load32(handle_ptr);
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    const u32 poll = c.AllocQuad(0);
    c.Store32(overlapped + offsetof(XOVERLAPPED, event), event);
    std::atomic<bool> release{false};
    StateOf(c.GetRuntime()).GetOverlappedDispatcher().CompleteDeferred(overlapped, [&] {
      SpinUntil([&] { return release.load(std::memory_order_acquire); });
      return rex::kernel::CompletionOptions{.result = 0, .length = 0};
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, poll}) == 0x102);  // STATUS_TIMEOUT
    release.store(true, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
               rex::kernel::X_ERROR_IO_PENDING &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, poll}) == 0);
  });
}

REX_TEST_CASE("A call with a completion routine leaves its event unsignaled", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
    const u32 event = c.Load32(handle_ptr);
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    const u32 poll = c.AllocQuad(0);
    c.Store32(overlapped + offsetof(XOVERLAPPED, event), event);
    // Never runs: the APC waits for an alertable wait this thread does not make.
    c.Store32(overlapped + offsetof(XOVERLAPPED, completion_routine), overlapped);
    StateOf(c.GetRuntime()).GetOverlappedDispatcher().Complete(overlapped, {.result = 0, .length = 0});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, poll}) == 0x102);  // STATUS_TIMEOUT
  });
}

REX_TEST_CASE("Deferred calls queued together each complete about 100 ms after their own call", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr int kCalls = 5;
    u32 overlapped[kCalls];
    const auto start = std::chrono::steady_clock::now();
    for (u32& o : overlapped) {
      o = c.Alloc(sizeof(XOVERLAPPED));
      StateOf(c.GetRuntime()).GetOverlappedDispatcher().CompleteDeferred(o, [] {
        return rex::kernel::CompletionOptions{.result = 0, .length = 0};
      });
    }
    const auto deadline = start + std::chrono::seconds(5);
    for (u32 o : overlapped) {
      while (c.LoadAcquire32(o + offsetof(XOVERLAPPED, result)) == rex::kernel::X_ERROR_IO_PENDING &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      REQUIRE(c.LoadAcquire32(o + offsetof(XOVERLAPPED, result)) == 0);
    }
    // Five queued back to back used to take 5 x 100 ms; now about 100 ms (loaded test machines get slack).
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(350));
  });
}
