// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_internal.h
 * @brief       Save point pieces shared by the in-process and file halves (macOS)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <functional>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include <rex/kernel/heap.h>
#include <rex/kernel/savepoint.h>
#include <rex/swap_fence_pacer.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "kernel/xma/decoder.h"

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

/** A rewind drops the swaps the abandoned timeline issued that the GPU never ran. Still counted,
    they kept every later VdSwap waiting out the pacer's whole timeout (50 ms: 18.8 fps). Pacing
    starts over as on a fresh command processor; a pacer with no command processor stays off. */
inline void RestartSwapPacing(SwapFencePacer& pacer) {
  if (pacer.active()) pacer.OnCommandProcessorStart();
}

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
  u32 space = 0;  // 0 virtual, 1 physical, 2 host-readable reserved virtual pages
  u32 base = 0;
  u32 size = 0;
  u32 protect = 0;
  std::vector<u8> data;
};

struct CacheFile {
  std::filesystem::path relative_path;
  std::vector<u8> data;
};

/** Captures the writable cache partitions below a user-data root. */
std::string CaptureCacheFiles(const std::filesystem::path& user_root,
                              std::vector<CacheFile>& files);
/** Replaces the writable cache partitions with a previously captured snapshot. */
bool RestoreCacheFiles(const std::filesystem::path& user_root, bool has_cache_root,
                       const std::vector<CacheFile>& files);
/** Recovers writable cache partitions from leftover .cache-backup-* directories after an interrupted swap. */
bool RecoverInterruptedCacheRestore(const std::filesystem::path& user_root);

/** Stages and atomically activates writable cache partitions, preserving backups if rollback rename fails. */
class CacheRestoreTransaction {
 public:
  CacheRestoreTransaction() = default;
  CacheRestoreTransaction(const CacheRestoreTransaction&) = delete;
  CacheRestoreTransaction& operator=(const CacheRestoreTransaction&) = delete;
  ~CacheRestoreTransaction();

  bool StageAndActivate(const std::filesystem::path& user_root, bool has_cache_root,
                        const std::vector<CacheFile>& files);
  void Commit();
  bool Rollback();

  [[nodiscard]] const std::filesystem::path& backup_dir() const { return backup_dir_; }

 private:
  void CleanupTempDirs(bool preserve_backup);

  std::filesystem::path root_;
  std::filesystem::path cache_root_;
  std::filesystem::path staging_dir_;
  std::filesystem::path backup_dir_;
  std::array<bool, 3> moved_to_backup_{};
  std::array<bool, 3> installed_staged_{};
  bool created_cache_root_ = false;
  bool active_ = false;
  bool committed_ = false;
};

/** Collects committed guest regions and host-readable reserved virtual pages. */
void CollectRegions(BaseHeap* heap, u32 space, const u8* membase, std::vector<Region>& out);

/**
 * Parks every kernel thread, runs `while_parked` (a non-empty string it returns is the error and
 * nothing is captured), then captures guest memory and the GPU state for the file writer.
 */
Stats CaptureInProcess(const std::function<std::string()>& while_parked = {});

/** Parks the title's threads for good and loads `path` into this process. Reply text. */
std::string LoadInProcess(const std::string& path, u32 frame);

/** The capture CaptureInProcess keeps; valid while its while_parked hook runs and after. */
const std::vector<Region>& CapturedRegions();
const std::vector<std::pair<BaseHeap*, BaseHeap::PageState>>& CapturedHeaps();
const std::vector<u8>& CapturedGraphicsState();
const std::vector<u8>& CapturedGraphicsPages();

bool CallGraphicsHook(int op, std::vector<u8>& state, std::vector<u8>& pages);

/** Parks guest VdSwap callers: for at most `bound` each until Hold, then until Release. */
void RequestVdSwapSafePoint(std::chrono::milliseconds bound);
void HoldVdSwapSafePoint();
void ReleaseVdSwapSafePoint();
bool IsAtVdSwapSafePoint(X_HANDLE thread_handle);
/** True with the park held (as HoldVdSwapSafePoint) when a thread is parked; one lock, so a
    bounded park cannot expire between the check and the hold. */
bool TryHoldVdSwapSafePoint();

/** Holds guest threads running in the VM at their next import (VmParkPoint) until released. */
void RequestVmPark();
void ReleaseVmPark();
/** The VM mark of the thread with this Mach port (null: none). False when another thread holds the
    registry lock, which a suspended thread may: the caller tries again. */
bool FindVmThreadMark(u32 port, VmThreadMark*& out);
/** Why the capture must wait: a thread the save does not keep (an engine thread running a DPC,
    timer or interrupt callback) is in guest code in the VM, half way through its guest memory
    writes. Empty when none is; guest_ports are the threads the save keeps. */
std::string VmEngineThreadInGuestCode(const std::vector<u32>& guest_ports);
/** Set while a title runs in the VM. */
VmResumeFn VmResume();

/** With the title parked: no parked thread holds a lock the capture needs (probe thread, 25 ms). */
bool ParkedLocksFree();

/** Set before RunAnalysisWhileParked resumes the threads of an analysis that ran out of time:
    the analysis stops at its next check instead of reading running threads. */
bool AnalysisAbandoned();

/** The control request for this safe point, under the request lock: false when none is pending
    (also when Control cancelled it after AtSafePoint's unlocked check). */
bool TakeRequest(u32 frame, int& op, std::string& path, u64& request);

/** Runs analysis off-thread and releases parked threads if it blocks past the limit. */
std::string RunAnalysisWhileParked(const std::function<std::string()>& analysis,
                                   const std::function<void()>& resume,
                                   std::chrono::milliseconds timeout);

/** The fingerprint a file carries: the executable and its sibling libraries. */
bool BuildUuid(u8 out[16]);

std::string WriteFile(const std::string& path, u32 frame);
/**
 * Loads a file. The whole file is read and checked first, then `stop_title` (when given) stops
 * the running title; a non-empty string from it refuses the load. A refusal, reported in
 * `refused`, leaves the title as it was. A failure after that ends the title.
 */
bool LoadFile(const std::string& path, bool launch, rex::ScopeGuard* module_fence = nullptr,
              const std::function<std::string()>& stop_title = {}, std::string* refused = nullptr);

/** Pauses just the XMA worker while replacing its saved decoder state. */
bool RestoreXmaSavepoint(XMADecoder& decoder, const XMADecoder::SavepointState& state);

}  // namespace rex::kernel::savepoint
