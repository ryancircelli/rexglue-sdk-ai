// SPDX-License-Identifier: 0BSD

#include <atomic>
#include <chrono>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include <rex/swap_fence_pacer.h>

TEST_CASE("SwapFencePacer does not block when inactive, disabled, or unkicked",
          "[gpu][swap_fence_pacer]") {
  rex::SwapFencePacer pacer;

  // Inactive: returns immediately.
  pacer.NoteSwapIssued();
  CHECK_FALSE(pacer.WaitBeforeSwap(std::chrono::milliseconds(50)));

  // Active, swap issued but not yet kicked to GPU: never blocks.
  pacer.OnCommandProcessorStart();
  pacer.NoteSwapIssued();
  CHECK_FALSE(pacer.WaitBeforeSwap(std::chrono::milliseconds(50)));

  // Disabled: never blocks even after a VSync wait streak is armed.
  pacer.OnWritePointerUpdated();
  pacer.OnSwapExecuted();
  pacer.WaitForVblankTick(std::chrono::milliseconds(1));
  pacer.OnWaitRegMemVsyncExit();
  pacer.OnGuestFenceWrite();

  pacer.NoteSwapIssued();
  pacer.OnWritePointerUpdated();
  pacer.SetEnabled(false);
  CHECK_FALSE(pacer.WaitBeforeSwap(std::chrono::milliseconds(50)));
  pacer.OnCommandProcessorShutdown();
}

TEST_CASE("SwapFencePacer sleeps until prior VSync swap fence completes and wakes immediately on VBlank",
          "[gpu][swap_fence_pacer]") {
  rex::SwapFencePacer pacer;
  pacer.OnCommandProcessorStart();

  // Frame 1: issued -> kicked -> swap executed -> sleeps in WAIT_REG_MEM -> woken by OnVblank.
  pacer.NoteSwapIssued();
  pacer.OnWritePointerUpdated();
  pacer.OnSwapExecuted();

  std::atomic<bool> vblank_wait_done{false};
  const auto vblank_start = std::chrono::steady_clock::now();
  std::thread gpu_thread([&] {
    pacer.WaitForVblankTick(std::chrono::milliseconds(500));
    pacer.OnWaitRegMemVsyncExit();
    vblank_wait_done.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    pacer.OnGuestFenceWrite();
  });

  // Give gpu_thread a moment to enter WaitForVblankTick.
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  // Frame 2 arrives at VdSwap while Frame 1 is in VSync WAIT_REG_MEM.
  std::atomic<bool> swap_wait_result{false};
  std::atomic<bool> swap_wait_done{false};
  std::thread guest_thread([&] {
    swap_wait_result.store(pacer.WaitBeforeSwap(std::chrono::milliseconds(500)),
                           std::memory_order_release);
    swap_wait_done.store(true, std::memory_order_release);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK_FALSE(vblank_wait_done.load(std::memory_order_acquire));
  CHECK_FALSE(swap_wait_done.load(std::memory_order_acquire));

  // VBlank fires -> GPU wakes well before the 500 ms timeout and writes the fence -> guest wakes.
  pacer.OnVblank();
  gpu_thread.join();
  guest_thread.join();

  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - vblank_start)
                              .count();
  CHECK(elapsed_ms < 200);
  CHECK(swap_wait_result.load(std::memory_order_acquire));
  CHECK(pacer.wait_count() == 1);
  CHECK(pacer.completed_swaps() == 1);

  pacer.OnCommandProcessorShutdown();
}

TEST_CASE("SwapFencePacer backs off automatically when swaps complete without VSync waits",
          "[gpu][swap_fence_pacer]") {
  rex::SwapFencePacer pacer;
  pacer.OnCommandProcessorStart();

  // Arm the VSync streak with one VSync-waited swap.
  pacer.NoteSwapIssued();
  pacer.OnWritePointerUpdated();
  pacer.OnSwapExecuted();
  pacer.WaitForVblankTick(std::chrono::milliseconds(1));
  pacer.OnWaitRegMemVsyncExit();
  pacer.OnGuestFenceWrite();

  // Subsequent swaps complete immediately (GPU-bound / VSync off) without sleeping in WAIT_REG_MEM.
  for (uint32_t i = 0; i < rex::SwapFencePacer::kDefaultVsyncStreak; ++i) {
    pacer.NoteSwapIssued();
    pacer.OnWritePointerUpdated();
    pacer.OnSwapExecuted();
    pacer.OnPrimaryBatchFinished();
  }

  // Now the streak has decayed to 0: next in-flight swap does not block VdSwap.
  pacer.NoteSwapIssued();
  pacer.OnWritePointerUpdated();
  CHECK_FALSE(pacer.WaitBeforeSwap(std::chrono::milliseconds(50)));
  pacer.OnCommandProcessorShutdown();
}

TEST_CASE("SwapFencePacer wakes blocked waiters immediately on command processor shutdown",
          "[gpu][swap_fence_pacer]") {
  rex::SwapFencePacer pacer;
  pacer.OnCommandProcessorStart();

  pacer.NoteSwapIssued();
  pacer.OnWritePointerUpdated();
  pacer.OnSwapExecuted();

  std::thread gpu_waiter([&] { pacer.WaitForVblankTick(std::chrono::milliseconds(1000)); });
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  const auto start = std::chrono::steady_clock::now();
  std::thread guest_waiter([&] { (void)pacer.WaitBeforeSwap(std::chrono::milliseconds(1000)); });
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  pacer.OnCommandProcessorShutdown();
  gpu_waiter.join();
  guest_waiter.join();

  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
          .count();
  CHECK(elapsed_ms < 200);
}
