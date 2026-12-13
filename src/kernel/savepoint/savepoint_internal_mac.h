// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_internal_mac.h
 * @brief       Shared internal types, wire format constants, and helpers for macOS savepoint files
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <mach/mach.h>

#include <rex/kernel/object/kernel_thread.h>
#include <rex/types.h>

#include "kernel/object_table.h"
#include "kernel/savepoint/savepoint_internal.h"
#include "kernel/savepoint/state_stream.h"

namespace rex::kernel {
class ModuleRegistry;
struct ModuleObject;
}  // namespace rex::kernel

namespace rex::kernel::savepoint {

// --- Wire format constants -----------------------------------------------------------------------

inline constexpr char kMagic[8] = {'R', 'E', 'X', 'S', 'P', '3', 0, 0};
inline constexpr u32 kVersion = 9;  // ThreadRec/body layout updates (self-suspend, kGuestPoll=5, GVAR).
inline constexpr u64 kArenaSize = 0x120000000ull;  // virtual view, then physical view at +4 GB
inline constexpr u32 kEnd = 0x21444E45;            // "END!"
inline constexpr u32 kGuestVariables = 0x52415647;  // "GVAR"
inline constexpr u32 kRW = kMemoryProtectRead | kMemoryProtectWrite;

using Clock = std::chrono::steady_clock;

// --- Strongly-typed thread blocked state ---------------------------------------------------------

/** Wire-serialized thread quiesce/blocked state. Values are part of the v9 on-disk format. */
enum class ThreadBlockedKind : u32 {
  kRunning = 0,      /**< Running in guest/recompiled code (not settled). */
  kImportBl = 1,     /**< Blocked in an import call; restarted at its bl instruction. */
  kNativeWait = 2,   /**< Blocked in a native wait; resumed as woken. */
  kUnstarted = 3,    /**< Created suspended, with no guest call stack yet. */
  kImportEntry = 4,  /**< Import re-entered with its caller's frame. */
  kGuestPoll = 5,    /**< Parked in rex_guest_poll, resumed right after the call. */
};

static_assert(static_cast<u32>(ThreadBlockedKind::kRunning) == 0);
static_assert(static_cast<u32>(ThreadBlockedKind::kImportBl) == 1);
static_assert(static_cast<u32>(ThreadBlockedKind::kNativeWait) == 2);
static_assert(static_cast<u32>(ThreadBlockedKind::kUnstarted) == 3);
static_assert(static_cast<u32>(ThreadBlockedKind::kImportEntry) == 4);
static_assert(static_cast<u32>(ThreadBlockedKind::kGuestPoll) == 5);
static_assert(sizeof(ThreadBlockedKind) == sizeof(u32));

constexpr bool IsValidThreadBlockedKind(u32 raw) noexcept {
  return raw <= static_cast<u32>(ThreadBlockedKind::kGuestPoll);
}

// --- Tagged section framing ----------------------------------------------------------------------

/**
 * Writes a length-prefixed optional snapshot section: [4-byte tag][4-byte byte_length][payload].
 * Newer readers can skip unknown tags cleanly without breaking format compatibility.
 */
inline void WriteTaggedSection(Writer& out, u32 tag, const std::function<void(Writer&)>& body) {
  Writer payload;
  body(payload);
  out.Put(tag);
  out.Put(static_cast<u32>(payload.bytes.size()));
  out.Put(payload.bytes.data(), payload.bytes.size());
}

// --- Shared macOS savepoint structs --------------------------------------------------------------

enum : u8 { kHostThread = 0, kGuestThread = 1, kExitedThread = 2 };

struct NativeImage {
  std::string name;
  u64 base = 0;
  std::vector<std::pair<u64, u64>> code, data;
  bool child_has_tls = false;
};

struct ThreadRec {
  X_HANDLE handle = 0;
  u32 thread_id = 0;  // key: a closed handle's value can be reused by a later thread
  ThreadBlockedKind blocked = ThreadBlockedKind::kRunning;
  u32 self_suspend = 0;  // blocked in its own NtSuspendThread: the restart adopts the saved count
  std::string import;    // kImportEntry: the exported import symbol, resolved again at load
  arm_thread_state64_t gp{};
  arm_neon_state64_t neon{};
  u64 band_lo = 0, band_top = 0, record = 0, ctx = 0;
  u64 tls_lo = 0, tls_hi = 0;
  std::vector<u8> ctx_bytes, band;
};

struct PendingModule {
  ModuleObject* module = nullptr;
  u32 hmodule_ptr = 0;
  u32 guest_xex_header = 0;
  std::vector<X_HANDLE> dependencies;
};

struct PendingThread {
  KernelThread::SaveRecord record;
};

struct Parked {
  u64 fp = 0;                    // offset 0: the park frame (written by rex_sp_park)
  std::atomic<u32> ready{0};     // offset 8: set once parked
  std::atomic<u32> canceled{0};  // offset 12: return without entering the saved guest frame
  mach_port_t port = 0;
  std::pair<u64, u64> tls{0, 0};
  u32 thread_id = 0;
  struct OwnedMutant {
    ObjectPin pin;
    u32 owner;
    i32 holds;
    bool abandoned;
  };
  std::vector<OwnedMutant> mutants;

  ~Parked() {
    if (port != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), port);
  }
};
static_assert(offsetof(Parked, ready) == 8);
static_assert(offsetof(Parked, canceled) == 12);

struct Reloc {
  struct R {
    u64 lo, hi;
    i64 delta;
  };
  std::vector<R> r;
  u64 guard_old = 0, guard_new = 0;  // stack-protector canary: random per process

  u64 operator()(u64 v) const {
    if (guard_old && v == guard_old) {
      return guard_new;
    }
    for (const R& x : r) {
      if (v >= x.lo && v < x.hi) {
        return u64(i64(v) + x.delta);
      }
    }
    return v;
  }
};

struct Head {
  u64 membase, ticks, time_base, guard, dpc_head, gfx_interrupt;
};

inline constexpr std::array<std::string_view, 3> kWritableCachePartitions = {
    "files", "cache0", "cache1"};

class CacheRestoreTransaction {
 public:
  CacheRestoreTransaction() = default;
  CacheRestoreTransaction(const CacheRestoreTransaction&) = delete;
  CacheRestoreTransaction& operator=(const CacheRestoreTransaction&) = delete;
  ~CacheRestoreTransaction();

  bool StageAndActivate(const std::filesystem::path& user_root, bool has_cache_root,
                        const std::vector<CacheFile>& files);
  void Commit();
  void Rollback();

 private:
  void CleanupTempDirs();

  std::filesystem::path root_;
  std::filesystem::path cache_root_;
  std::filesystem::path staging_dir_;
  std::filesystem::path backup_dir_;
  std::array<bool, kWritableCachePartitions.size()> moved_to_backup_{};
  std::array<bool, kWritableCachePartitions.size()> installed_staged_{};
  bool created_cache_root_ = false;
  bool active_ = false;
  bool committed_ = false;
};

// --- Shared internal functions across quiesce / serialize / restore ------------------------------

// savepoint_quiesce_mac.cpp
bool FuncToFile(const void* f, std::string& image, u64& offset);
void* FileToFunc(const std::string& image, u64 offset);
std::vector<NativeImage> GetNativeImages(ModuleRegistry& modules);
std::pair<u64, u64> ExeTlsBlock();
bool LookupTlsBlock(u32 thread_id, std::pair<u64, u64>& out);
void StoreTlsBlock(u32 thread_id, std::pair<u64, u64> block);
bool StillWaiting(mach_port_t port, const arm_thread_state64_t& gp);
std::string AnalyzeThread(X_HANDLE handle, mach_port_t port, const arm_thread_state64_t& gp,
                          const arm_neon_state64_t& neon, void* ctx,
                          const std::vector<NativeImage>& images, ThreadRec& rec);
bool ValidCacheRelativePath(const std::filesystem::path& path);
u64 LandingAddress();
std::vector<BaseHeap*> AllHeaps();
void SyncHeapAccess(BaseHeap* heap);

// savepoint_serialize_mac.cpp
void PutRec(Writer& out, const ThreadRec& rec);
ThreadRec GetRec(Reader& in);
void PutSaveRecord(Writer& out, const KernelThread::SaveRecord& r);
KernelThread::SaveRecord GetSaveRecord(Reader& in);
ObjectTable::StateHooks FileSaveHooks();

// savepoint_restore_mac.cpp
ObjectTable::StateHooks FileLoadHooks(std::vector<PendingThread>& threads,
                                      const std::vector<ObjectPin>& live_objects,
                                      std::vector<PendingModule>& modules);

}  // namespace rex::kernel::savepoint

extern "C" u64 rex_sp_park(rex::kernel::savepoint::Parked* parked);
