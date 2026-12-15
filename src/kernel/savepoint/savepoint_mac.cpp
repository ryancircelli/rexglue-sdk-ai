// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_mac.cpp
 * @brief       Save points on macOS: parking threads, the in-process save point, the control
 *              channel
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <mach/mach.h>
#include <mach/semaphore.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <rex/kernel/game_patches.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_state.h>
#include <rex/logging/log_category.h>
#include <rex/ui/ios_host_surface_c.h>
#include <rex/memory/virtual_memory.h>
#include <rex/xam/content_manager.h>

#include "kernel/dispatcher.h"
#include "kernel/apu.h"
#include "kernel/module_registry.h"
#include "kernel/object_table.h"
#include "kernel/savepoint/savepoint_internal.h"
#include "kernel/savepoint/state_stream.h"
#include "kernel/thread_registry.h"
#include "kernel/title_state.h"

namespace rex::kernel::savepoint {

TitleState& State() {
  return StateOf(*TitleState::GetActive());
}
ObjectTable& Table() {
  return static_cast<ObjectTable&>(State().GetObjectTable());
}
ThreadRegistry& Registry() {
  return static_cast<ThreadRegistry&>(State().GetThreadRegistry());
}
GuestAddressSpace& Memory() {
  return *State().GetAddressSpace();
}

namespace {

using Clock = std::chrono::steady_clock;
double Ms(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

std::atomic<void*> g_gfx{nullptr};
std::atomic<GraphicsHook> g_gfx_hook{nullptr};
std::atomic<bool> g_vdswap_requested{false};
std::mutex g_vdswap_mutex;
std::condition_variable g_vdswap_cv;
std::unordered_set<X_HANDLE> g_vdswap_parked;
bool g_vdswap_held = false;          // a capture is running: parked threads stay until release
Clock::duration g_vdswap_bound{};     // until then, a park ends after this long

struct Snapshot {
  std::vector<Region> regions;
  std::vector<std::pair<BaseHeap*, BaseHeap::PageState>> heaps;
  std::vector<u8> gfx_state, gfx_pages;
} g_snap;

mach_port_t PortOf(KernelThread& thread) {
  return thread.GetThread() ? mach_port_t(thread.GetThread()->GetSystemID()) : MACH_PORT_NULL;
}

void CollectRegionsImpl(BaseHeap* heap, u32 space, const u8* membase, std::vector<Region>& out) {
  u64 addr = heap->GetHeapBase();
  const u64 end = u64(heap->GetHeapBase()) + heap->GetHeapSize();
  while (addr < end) {
    HeapAllocation info{};
    if (!heap->QueryRegionInfo(u32(addr), &info)) {
      break;
    }
    const u32 size = info.region_size ? info.region_size : heap->GetPageSize();
    if ((info.state & kMemoryAllocationCommit) && info.protect != kMemoryProtectNoAccess &&
        info.region_size) {
      out.push_back({space, u32(addr), size, info.protect,
                     std::vector<u8>(membase + addr, membase + addr + size)});
    } else if (!space && (info.state & kMemoryAllocationReserve) && info.region_size &&
               heap->GetPageSize() >= rex::memory::GetPageSize()) {
      // Some 64 KB heaps leave decommitted bytes host-readable; a title may still read them
      // before recommitting. Keep nonzero readable pages without marking them committed on load.
      const size_t page_size = heap->GetPageSize();
      const size_t host_page_size = rex::memory::GetPageSize();
      for (u32 offset = 0; offset + page_size <= size; offset += page_size) {
        const u8* page = membase + addr + offset;
        bool readable = true;
        for (size_t host_offset = 0; host_offset < page_size; host_offset += host_page_size) {
          // vm_region_64, not mach_vm_region: the iOS SDK refuses <mach/mach_vm.h>; both are 64-bit on arm64.
          vm_address_t region = reinterpret_cast<vm_address_t>(page + host_offset);
          const vm_address_t target = region;
          vm_size_t region_size = 0;
          vm_region_basic_info_data_64_t region_info{};
          mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
          mach_port_t object = MACH_PORT_NULL;
          const kern_return_t result = vm_region_64(
              mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
              reinterpret_cast<vm_region_info_t>(&region_info), &count, &object);
          if (object != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), object);
          }
          if (result != KERN_SUCCESS || target < region ||
              target + host_page_size > region + region_size ||
              !(region_info.protection & VM_PROT_READ)) {
            readable = false;
            break;
          }
        }
        if (readable && std::any_of(page, page + page_size, [](u8 value) { return value != 0; })) {
          out.push_back({2, u32(addr) + offset, u32(page_size), 0,
                         std::vector<u8>(page, page + page_size)});
        }
      }
    }
    addr += size;
  }
}

constexpr u32 kVirtualHeaps[] = {0x00000000, 0x40000000, 0x80000000, 0x90000000};
// Views over the physical heap with page tables of their own.
constexpr u32 kViewHeaps[] = {0xA0000000, 0xC0000000, 0xE0000000};


// A thread parked while it holds a host lock the capture needs (object table, thread registry,
// a heap, a malloc zone) deadlocks the capture. A helper thread takes each of those on request; if
// it cannot finish in 25 ms a parked thread holds one: resume everyone and park again. A stuck
// probe finishes once the threads run again. Mach suspension leaves guest suspend counts alone.
semaphore_t g_probe_sem;
std::atomic<u64> g_probe_req{0}, g_probe_done{0};
void* ProbeMain(void*) {
  for (;;) {
    semaphore_wait(g_probe_sem);
    const u64 gen = g_probe_req.load();
    for (size_t n : {16u, 96u, 1024u, 16384u, 200000u, 3u << 20}) {
      void* volatile p = std::malloc(n);
      std::free(p);
    }
    { auto pins = Table().GetAll(); }
    { auto pins = Registry().All(); }
    { std::lock_guard lock(g_vdswap_mutex); }  // the analysis asks IsAtVdSwapSafePoint
    State().GetFileSystem()->WaitUnlocked();  // a parked file call would hang package reopening
    State().GetContentManager().WaitUnlocked();  // so would a parked content call (thumbnails)
    bool heaps_idle = Memory().GetPhysicalHeap()->IsIdle();
    for (u32 base : kVirtualHeaps) {
      if (BaseHeap* heap = Memory().LookupHeap(base)) {
        heaps_idle = heaps_idle && heap->IsIdle();
      }
    }
    for (u32 base : kViewHeaps) {
      if (BaseHeap* heap = Memory().LookupHeap(base)) {
        heaps_idle = heaps_idle && heap->IsIdle();
      }
    }
    if (heaps_idle && patches::GuestStateIdle()) {
      g_probe_done.store(gen);
    }
  }
  return nullptr;
}
void StartProbe() {
  static std::once_flag once;
  std::call_once(once, [] {
    semaphore_create(mach_task_self(), &g_probe_sem, SYNC_POLICY_FIFO, 0);
    pthread_t t;
    pthread_create(&t, nullptr, ProbeMain, nullptr);
    pthread_detach(t);
  });
}
}  // namespace

void VdSwapSafePoint(X_HANDLE thread_handle) {
  if (!thread_handle || !g_vdswap_requested.load(std::memory_order_acquire)) {
    return;
  }
  std::unique_lock lock(g_vdswap_mutex);
  if (!g_vdswap_requested.load(std::memory_order_acquire)) {
    return;
  }
  g_vdswap_parked.insert(thread_handle);
  const auto released = [] { return !g_vdswap_requested.load(std::memory_order_acquire); };
  // Until a capture holds the threads the park is bounded: the command processor may be waiting
  // (WAIT_REG_MEM) on something this thread writes after the swap, and then never comes back to the
  // safe point that starts the capture.
  g_vdswap_cv.wait_until(lock, Clock::now() + g_vdswap_bound,
                         [&] { return released() || g_vdswap_held; });
  if (g_vdswap_held) g_vdswap_cv.wait(lock, released);
  g_vdswap_parked.erase(thread_handle);
}

// --- Zero-JIT VM threads -------------------------------------------------------------------------

namespace {
std::mutex g_vm_marks_mutex;
std::unordered_map<u32, VmThreadMark*> g_vm_marks;  // Mach port -> that thread's mark
std::atomic<bool> g_vm_park{false};
std::mutex g_vm_park_mutex;
std::condition_variable g_vm_park_cv;
std::atomic<VmResumeFn> g_vm_resume{nullptr};

struct VmMarkSlot {
  VmThreadMark mark;
  const u32 port = pthread_mach_thread_np(pthread_self());
  VmMarkSlot() {
    std::lock_guard lock(g_vm_marks_mutex);
    g_vm_marks[port] = &mark;
  }
  ~VmMarkSlot() {
    std::lock_guard lock(g_vm_marks_mutex);
    if (auto it = g_vm_marks.find(port); it != g_vm_marks.end() && it->second == &mark) {
      g_vm_marks.erase(it);
    }
  }
};
}  // namespace

VmThreadMark& CurrentVmThreadMark() {
  thread_local VmMarkSlot slot;
  return slot.mark;
}

void VmParkPoint(VmThreadMark& mark) {
  if (!g_vm_park.load(std::memory_order_acquire) || mark.depth.load(std::memory_order_relaxed) != 1) {
    return;  // a nested entry runs on until it is back at its first level
  }
  KernelThread* self = KernelThread::GetCallingThread();
  if (!self || !self->IsGuestThread()) {
    return;  // an engine thread running a guest callback is not saved
  }
  std::unique_lock lock(g_vm_park_mutex);
  mark.parked.store(1, std::memory_order_release);
  // Bounded as a safety net: the capture releases it within its 2 s budget.
  g_vm_park_cv.wait_for(lock, std::chrono::seconds(5),
                        [] { return !g_vm_park.load(std::memory_order_acquire); });
  mark.parked.store(0, std::memory_order_release);
}

void RequestVmPark() {
  g_vm_park.store(true, std::memory_order_release);
}

void ReleaseVmPark() {
  {
    std::lock_guard lock(g_vm_park_mutex);
    g_vm_park.store(false, std::memory_order_release);
  }
  g_vm_park_cv.notify_all();
}

bool FindVmThreadMark(u32 port, VmThreadMark*& out) {
  std::unique_lock lock(g_vm_marks_mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    return false;
  }
  const auto it = g_vm_marks.find(port);
  out = it == g_vm_marks.end() ? nullptr : it->second;
  return true;
}

std::string VmEngineThreadInGuestCode(const std::vector<u32>& guest_ports) {
  std::unique_lock lock(g_vm_marks_mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    return "a VM thread was stopped while it registered";
  }
  for (const auto& [port, mark] : g_vm_marks) {
    if (mark->depth.load(std::memory_order_acquire) && std::ranges::find(guest_ports, port) == guest_ports.end()) {
      char name[64] = {};
      if (pthread_t pt = pthread_from_mach_thread_np(port)) pthread_getname_np(pt, name, sizeof(name));
      return std::format("engine thread '{}' is running guest code in the VM", name);
    }
  }
  return {};
}

void SetVmResume(VmResumeFn fn) {
  g_vm_resume.store(fn, std::memory_order_release);
}

VmResumeFn VmResume() {
  return g_vm_resume.load(std::memory_order_acquire);
}

void RequestVdSwapSafePoint(std::chrono::milliseconds bound) {
  std::lock_guard lock(g_vdswap_mutex);
  if (!g_vdswap_requested.load(std::memory_order_acquire)) {
    g_vdswap_bound = bound;
    g_vdswap_requested.store(true, std::memory_order_release);
  }
}

void HoldVdSwapSafePoint() {
  std::lock_guard lock(g_vdswap_mutex);
  g_vdswap_held = true;
  g_vdswap_requested.store(true, std::memory_order_release);
}

void ReleaseVdSwapSafePoint() {
  {
    std::lock_guard lock(g_vdswap_mutex);
    g_vdswap_held = false;
    g_vdswap_requested.store(false, std::memory_order_release);
  }
  g_vdswap_cv.notify_all();
}

bool TryHoldVdSwapSafePoint() {
  std::lock_guard lock(g_vdswap_mutex);
  if (g_vdswap_parked.empty()) return false;
  g_vdswap_held = true;
  g_vdswap_requested.store(true, std::memory_order_release);
  return true;
}

bool IsAtVdSwapSafePoint(X_HANDLE thread_handle) {
  std::lock_guard lock(g_vdswap_mutex);
  return g_vdswap_parked.contains(thread_handle);
}

void CollectRegions(BaseHeap* heap, u32 space, const u8* membase, std::vector<Region>& out) {
  CollectRegionsImpl(heap, space, membase, out);
}

bool ParkedLocksFree() {
  const u64 gen = ++g_probe_req;
  semaphore_signal(g_probe_sem);
  for (int i = 0; i < 25 && g_probe_done.load() < gen; ++i) {
    usleep(1000);
  }
  return g_probe_done.load() >= gen;
}

namespace {
std::atomic<bool> g_analysis_abandoned{false};
}  // namespace

bool AnalysisAbandoned() {
  return g_analysis_abandoned.load(std::memory_order_acquire);
}

std::string RunAnalysisWhileParked(const std::function<std::string()>& analysis,
                                   const std::function<void()>& resume,
                                   std::chrono::milliseconds timeout) {
  g_analysis_abandoned.store(false, std::memory_order_release);
  std::mutex hook_mutex;
  std::condition_variable hook_cv;
  bool hook_done = false;
  std::string hook_error;
  std::thread hook([&] {
    std::string error = analysis();
    {
      std::lock_guard lock(hook_mutex);
      hook_error = std::move(error);
      hook_done = true;
    }
    hook_cv.notify_one();
  });
  std::unique_lock hook_lock(hook_mutex);
  if (!hook_cv.wait_for(hook_lock, timeout, [&] { return hook_done; })) {
    hook_lock.unlock();
    g_analysis_abandoned.store(true, std::memory_order_release);  // before the threads run again
    resume();
    hook.join();
    return "busy (save-point analysis held threads parked for 3 s; try again)";
  }
  std::string error = std::move(hook_error);
  hook_lock.unlock();
  hook.join();
  return error;
}

namespace {

std::vector<ThreadPin> ParkThreadsOnce(bool include_guests) {
  // Reserve while every thread is running. Growing this vector after a suspension can wait on
  // malloc locks owned by one of the threads we just parked.
  std::vector<ThreadPin> all = Registry().All();
  std::vector<ThreadPin> parked;
  parked.reserve(all.size());
  KernelThread* self = KernelThread::GetCallingThread();
  for (ThreadPin& pin : all) {
    if (pin.GetThread() == self || !pin->GetThread() ||
        (!include_guests && pin->IsGuestThread())) {
      continue;
    }
    const mach_port_t port = PortOf(*pin);
    if (port == MACH_PORT_NULL || thread_suspend(port) != KERN_SUCCESS) {
      continue;  // exited
    }
    parked.push_back(std::move(pin));
  }
  return parked;
}

void ResumeAll(std::vector<ThreadPin>& parked) {
  for (ThreadPin& pin : parked) {
    thread_resume(PortOf(*pin));
  }
  parked.clear();
}

// Empty + *busy: a parked thread kept holding a host lock for 3 s; every thread runs again.
std::vector<ThreadPin> ParkThreads(bool* busy, bool include_guests = true) {
  *busy = false;
  StartProbe();
  const auto start = Clock::now();
  for (;;) {
    std::vector<ThreadPin> parked = ParkThreadsOnce(include_guests);
    if (ParkedLocksFree()) {
      return parked;
    }
    ResumeAll(parked);
    if (Clock::now() - start > std::chrono::seconds(3)) {
      *busy = true;
      return {};
    }
    usleep(200);
  }
}

}  // namespace

void SetGraphicsHook(void* gfx, GraphicsHook hook) {
  g_gfx_hook.store(hook, std::memory_order_release);
  g_gfx.store(gfx, std::memory_order_release);
}

bool CallGraphicsHook(int op, std::vector<u8>& state, std::vector<u8>& pages) {
  void* gfx = g_gfx.load(std::memory_order_acquire);
  GraphicsHook hook = g_gfx_hook.load(std::memory_order_acquire);
  return gfx && hook && hook(gfx, op, state, pages);
}

const std::vector<Region>& CapturedRegions() {
  return g_snap.regions;
}
const std::vector<std::pair<BaseHeap*, BaseHeap::PageState>>& CapturedHeaps() {
  return g_snap.heaps;
}
const std::vector<u8>& CapturedGraphicsState() {
  return g_snap.gfx_state;
}
const std::vector<u8>& CapturedGraphicsPages() {
  return g_snap.gfx_pages;
}

Stats CaptureInProcess(const std::function<std::string()>& while_parked) {
  Stats st;
  GuestAddressSpace& mem = Memory();
  const auto t0 = Clock::now();
  bool busy = false;
  std::vector<ThreadPin> parked = ParkThreads(&busy);
  if (busy) {
    st.error = "busy (a game thread kept holding a host lock; try again)";
    return st;
  }
  for (ThreadPin& pin : parked) {
    if (pin->IsGuestThread() && !pin->IsExiting() && pin->GetSuspendCount() != 0 &&
        !pin->IsSelfSuspendWaiting() &&
        (pin->IsRunning() || !(pin->GetCreationParams()->creation_flags & kXCreateSuspended))) {
      // A thread suspended from creation, or waiting in its own NtSuspendThread, can be rebuilt;
      // one another thread suspended has host suspend frames a load cannot rebuild.
      const X_HANDLE handle = pin->GetHandle();
      ResumeAll(parked);
      st.error = std::format("busy (guest thread {:08X} is suspended; try again)", handle);
      return st;
    }
  }
  const auto t1 = Clock::now();
  // The file writer looks at the parked threads first: a thread caught mid-wait means a retry,
  // before anything is copied.
  if (while_parked) {
    // Keeps the pins: an analysis still nudging after the timeout can suspend a thread again, and
    // the ResumeAll below (after the analysis ended) releases it.
    auto resume_keep = [&] {
      for (ThreadPin& pin : parked) thread_resume(PortOf(*pin));
    };
    std::string error = RunAnalysisWhileParked(while_parked, resume_keep,
                                               std::chrono::seconds(3));
    if (!error.empty()) {
      ResumeAll(parked);
      st.error = error;
      return st;
    }
  }
  g_snap = Snapshot{};
  if (!CallGraphicsHook(0, g_snap.gfx_state, g_snap.gfx_pages)) {
    ResumeAll(parked);
    st.error = "the GPU state was not saved (checkpoint synchronization failed)";
    return st;
  }
  for (u32 base : kVirtualHeaps) {
    if (BaseHeap* heap = mem.LookupHeap(base)) {
      g_snap.heaps.emplace_back(heap, heap->CapturePageState());
      CollectRegions(heap, 0, mem.GetVirtualMembase(), g_snap.regions);
    }
  }
  for (u32 base : kViewHeaps) {
    if (BaseHeap* heap = mem.LookupHeap(base)) {
      g_snap.heaps.emplace_back(heap, heap->CapturePageState());
    }
  }
  BaseHeap* physical = mem.GetPhysicalHeap();
  g_snap.heaps.emplace_back(physical, physical->CapturePageState());
  CollectRegions(physical, 1, mem.GetPhysicalMembase(), g_snap.regions);
  for (const Region& r : g_snap.regions) {
    st.bytes += r.size;
  }
  st.regions = u32(g_snap.regions.size());
  st.threads = u32(parked.size());
  const auto t2 = Clock::now();
  ResumeAll(parked);
  st.park_ms = Ms(t0, t1);
  st.work_ms = Ms(t1, t2);
  st.ok = true;
  return st;
}

namespace {

// Let the host stacks unwind while their original wait objects and guest memory still exist.
bool RetireGuestThreads(std::vector<ThreadPin> threads) {
  for (const auto& thread : threads) {
    thread->RequestStop();
    while (thread->GetSuspendCount() > 0 && thread->Resume() == X_STATUS_SUCCESS) {}
  }
  const auto until = Clock::now() + std::chrono::seconds(3);
  for (const auto& thread : threads) {
    auto result = rex::platform::Wait(thread->GetThread(), false, std::chrono::milliseconds(5));
    while (result == rex::platform::WaitResult::kTimeout && Clock::now() < until) {
      thread->ForceStop();
      result = rex::platform::Wait(thread->GetThread(), false, std::chrono::milliseconds(5));
    }
    if (result != rex::platform::WaitResult::kSuccess) {
      REXSYS_ERROR("[savepoint] guest thread {:08X} did not retire (guest suspend count {})", thread->GetHandle(),
                   thread->GetSuspendCount());
      return false;
    }
  }
  return true;
}

}  // namespace

std::string LoadInProcess(const std::string& path, u32 frame) {
  if (path.empty() || ::access(path.c_str(), R_OK) != 0) {
    return "error no savepoint (send savepoint save first)";
  }
  const auto t0 = Clock::now();
  APU* apu = State().GetAPU();
  const bool apu_was_paused = apu && apu->IsPaused();
  rex::ScopeGuard resume_apu;
  std::vector<ThreadPin> parked;
  rex::ScopeGuard module_fence;
  std::unique_lock rewind_lock(State().GetGuestRewindMutex(), std::defer_lock);
  bool retiring = false;
  size_t retired = 0;
  // The loader calls this once the whole file checked out: a bad file leaves the game running.
  const auto stop_title = [&]() -> std::string {
    if (!rewind_lock.try_lock() || !State().IsTitleLaunched() || State().IsTerminatingTitle()) {
      return "busy (the title is exiting)";
    }
    REXSYS_INFO("[savepoint] rewind: parking audio");
    // Keep engine threads out of ParkThreads while the file loader restores audio state.
    if (apu && !apu_was_paused) {
      if (!apu->SetPaused(true)) return "busy (the audio worker stayed in a game callback; try again)";
      resume_apu = rex::ScopeGuard([apu] { apu->SetPaused(false); });
    }
    REXSYS_INFO("[savepoint] rewind: parking title threads");
    bool busy = false;
    parked = ParkThreads(&busy);
    if (busy) return "busy (a game thread kept holding a host lock; try again)";
    auto& modules = static_cast<ModuleRegistry&>(State().GetModuleRegistry());
    if (!modules.TryBeginSavepoint()) {
      ResumeAll(parked);
      return "busy (a module load or unload is in progress; try again)";
    }
    module_fence = rex::ScopeGuard([&modules] { modules.EndSavepoint(); });
    auto& dispatch = static_cast<Dispatcher&>(State().GetDPCQueue());
    if (!dispatch.TryAbandonForRewind()) {
      module_fence.Reset();
      ResumeAll(parked);
      return "busy (a timer or deferred callback is in progress; try again)";
    }
    State().SetRetiringGuestThreads(true);
    retiring = true;
    auto guests = Registry().All();
    std::erase_if(guests, [](const auto& pin) { return !pin->IsGuestThread(); });
    retired = guests.size();
    ResumeAll(parked);
    if (!RetireGuestThreads(std::move(guests))) {
      return "a guest thread did not stop during rewind; restart the title";
    }

    parked = ParkThreads(&busy, /*include_guests=*/false);
    if (busy || !dispatch.TryAbandonForRewind()) {
      return "dispatch did not become idle during rewind; restart the title";
    }
    REXSYS_INFO("[savepoint] rewind: restoring {} after retiring {} guest threads", path, retired);
    return {};
  };
  std::string refused;
  const bool ok = LoadFile(path, false, &module_fence, stop_title, &refused);
  module_fence.Reset();
  if (retiring) State().SetRetiringGuestThreads(false);
  ResumeAll(parked);  // the engine's own threads
  resume_apu.Reset();
  if (rewind_lock.owns_lock()) rewind_lock.unlock();
  if (!refused.empty()) return "error " + refused;
  if (!ok) {
    return "error the load failed after the title's threads stopped (see the log); restart it";
  }
  return std::format("ok load frame={} ms={:.1f} threads={}", frame, Ms(t0, Clock::now()), retired);
}

// The control channel: a request waits for the command processor's next safe point.
namespace {
std::mutex g_control_mutex;  // one request at a time
std::mutex g_mutex;
std::condition_variable g_cv;
std::atomic<bool> g_requested{false};
int g_op = 0;  // 1 save, 2 load, 3 file
std::string g_path;
std::string g_reply;
bool g_done = false;
bool g_picked_up = false;
u32 g_picked_frame = 0;
u64 g_request = 0;  // which Control call the fields belong to; a late finish of an abandoned one is dropped
// Command-processor thread only: the save request whose VdSwap park started at g_armed_at.
u64 g_armed = 0;
Clock::time_point g_armed_at;
}  // namespace

bool TakeRequest(u32 frame, int& op, std::string& path, u64& request) {
  std::lock_guard lock(g_mutex);
  // Control cancels a timed-out request under this lock; AtSafePoint's first check is unlocked.
  if (!g_requested.load(std::memory_order_relaxed)) return false;
  request = g_request;
  op = g_op;
  path = g_path;
  g_picked_up = true;
  if (g_picked_frame == 0) g_picked_frame = frame;
  return true;
}

void AtSafePoint(u32 frame) {
  if (!g_requested.load(std::memory_order_acquire)) {
    if (g_armed) {  // abandoned before its capture: the title must not stay parked
      g_armed = 0;
      ReleaseVdSwapSafePoint();
    }
    return;
  }
  int op;
  std::string path;
  u64 request;
  if (!TakeRequest(frame, op, path, request)) return;
  const auto finish = [request](std::string reply) {
    {
      std::lock_guard lock(g_mutex);
      if (request != g_request) return;
      g_reply = std::move(reply);
      g_done = true;
      g_requested.store(false, std::memory_order_release);
    }
    g_cv.notify_all();
  };
  // A save or load ends the open Metal command buffer, whose commit waits for the foreground:
  // refuse instead of holding the caller until the app comes back.
  if (rex_ios_is_backgrounded()) {
    if (g_armed) {
      g_armed = 0;
      ReleaseVdSwapSafePoint();
    }
    return finish("error the app is in the background (save before rex_ios_set_backgrounded(true))");
  }
  // A save first lets the title's render thread reach its next VdSwap while this thread (the
  // command processor) keeps running: a frame that waits in game code for the GPU (ring space, a
  // fence) cannot get there while the capture holds the command processor, and was then saved
  // running game code. A title that stopped presenting is captured after 2 s, as before.
  if (op != 2) {
    if (g_armed != request) {
      g_armed = request;
      g_armed_at = Clock::now();
      RequestVdSwapSafePoint(std::chrono::seconds(2));
    }
    const bool parked = TryHoldVdSwapSafePoint();
    if (!parked && Clock::now() - g_armed_at < std::chrono::seconds(2)) {
      return;
    }
    g_armed = 0;  // WriteFile holds the park from here and releases it
    REXSYS_INFO("[savepoint] save: {} after {:.1f} ms",
                parked ? "render thread parked at VdSwap" : "no VdSwap park", Ms(g_armed_at, Clock::now()));
  }
  // An unnamed save point is a file of this process's own, loaded with "savepoint load".
  const std::string own = std::format("{}/rex-savepoint-{}.sp",
                                      std::filesystem::temp_directory_path().string(), getpid());
  std::string reply;
  if (op == 3) {
    reply = WriteFile(path, frame);
  } else if (op == 1) {
    reply = WriteFile(own, frame);
    if (reply.starts_with("ok file")) {
      reply.replace(0, 7, "ok save");
    }
  } else {
    reply = LoadInProcess(path.empty() ? own : path, frame);
  }
  finish(std::move(reply));
}

std::string Control(std::string_view op, u32 timeout_ms) {
  int code = 0;
  std::string path;
  if (op == "save") {
    code = 1;
  } else if (op == "load") {
    code = 2;
  } else if (op.starts_with("load ")) {  // a save point file of this build, loaded in place
    code = 2;
    path = std::string(op.substr(5));
  } else if (op.starts_with("file ") || op.starts_with("save ")) {  // gate.py save sends "save PATH"
    code = 3;
    path = std::string(op.substr(5));
  } else {
    return "error usage: savepoint save|load|load PATH|file PATH|save PATH (a file loads at launch: "
           "--kernel.load_savepoint)";
  }
  if (!TitleState::GetActive()) {
    return "error no title is running";
  }
  std::lock_guard control(g_control_mutex);
  std::unique_lock lock(g_mutex);
  g_op = code;
  g_path = path;
  g_done = false;
  g_picked_up = false;
  g_picked_frame = 0;
  ++g_request;
  g_requested.store(true, std::memory_order_release);
  if (!g_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [] { return g_done; })) {
    // A stopped process (SIGSTOP) can outlast the timeout: give a pickup 2 s more, and once
    // picked up wait for the end (the save bounds itself; 10 min outlasts a stopped process, and
    // a worker hung inside the save no longer blocks the caller and every later request).
    if (!g_picked_up) g_cv.wait_for(lock, std::chrono::seconds(2), [] { return g_done || g_picked_up; });
    if (g_picked_up) g_cv.wait_for(lock, std::chrono::minutes(10), [] { return g_done; });
  }
  if (!g_done) {
    g_requested.store(false, std::memory_order_release);
    if (g_picked_up) {
      return std::format("error save point picked up at frame {} but did not finish before timeout",
                         g_picked_frame);
    }
    return "error timeout (no command-processor safe point; is the game rendering?)";
  }
  return g_reply;
}

}  // namespace rex::kernel::savepoint

extern "C" REX_KERNEL_API void rex_savepoint_call(const char* operation, const char* argument,
                                                    unsigned timeout_ms, std::string* out) {
  if (!out) return;
  const std::string_view op = operation ? operation : "";
  const std::string_view arg = argument ? argument : "";
  *out = op == "check" ? rex::kernel::savepoint::Check(std::string(arg))
                        : op == "control" ? rex::kernel::savepoint::Control(arg, timeout_ms)
                                           : "error unknown savepoint operation";
}
