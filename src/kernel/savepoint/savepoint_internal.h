/**
 * @file        kernel/savepoint/savepoint_internal.h
 * @brief       Save point pieces shared by the in-process and file halves (macOS)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>
#include <string>
#include <vector>

#include <rex/kernel/heap.h>
#include <rex/kernel/savepoint.h>
#include <rex/types.h>

namespace rex::kernel {
class GuestAddressSpace;
class KernelThread;
class ObjectTable;
class ThreadRegistry;
class TitleRuntime;
class TitleState;
}  // namespace rex::kernel

namespace rex::kernel::savepoint {

TitleState& State();
ObjectTable& Table();
ThreadRegistry& Registry();
GuestAddressSpace& Memory();

struct Stats {
  bool ok = false;
  u32 threads = 0;
  u32 regions = 0;
  u64 bytes = 0;
  double park_ms = 0;
  double work_ms = 0;
  std::string error;
};

/** One committed guest region as captured. */
struct Region {
  u32 space = 0;  // 0 virtual, 1 physical
  u32 base = 0;
  u32 size = 0;
  u32 protect = 0;
  std::vector<u8> data;
};

/** One parked thread as captured. */
struct ThreadCapture {
  KernelThread* thread = nullptr;
  u32 port = 0;
  std::vector<u8> gp;    // arm_thread_state64_t
  std::vector<u8> neon;  // arm_neon_state64_t
  std::vector<u8> ctx;   // PPCContext
};

/**
 * Parks every kernel thread, runs `while_parked` (a non-empty string it returns is the error and
 * nothing is captured), then captures the title into memory, kept for RewindInProcess.
 */
Stats CaptureInProcess(const std::function<std::string()>& while_parked = {});
Stats RewindInProcess();

/** The capture CaptureInProcess keeps; valid while its while_parked hook runs and after. */
const std::vector<Region>& CapturedRegions();
const std::vector<ThreadCapture>& CapturedThreads();
const std::vector<u8>& CapturedObjects();
const std::vector<std::pair<BaseHeap*, BaseHeap::PageState>>& CapturedHeaps();
const std::vector<u8>& CapturedGraphicsState();
const std::vector<u8>& CapturedGraphicsPages();

bool CallGraphicsHook(int op, std::vector<u8>& state, std::vector<u8>& pages);

std::string WriteFile(const std::string& path, u32 frame);
bool LoadFile(const std::string& path);

}  // namespace rex::kernel::savepoint
