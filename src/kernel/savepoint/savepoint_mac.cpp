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
#include <format>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <mach/mach.h>
#include <mach/semaphore.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_state.h>
#include <rex/logging/log_category.h>

#include "kernel/dispatcher.h"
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

struct HostThread {
  ThreadPin thread;
  mach_port_t port = 0;
  arm_thread_state64_t gp{};
  arm_neon_state64_t neon{};
  // Blocked inside a BSD syscall / Mach trap at capture (pc just after `svc #0x80`, waiting).
  bool in_syscall = false;
  u64 stack_lo = 0;
  std::vector<u8> stack;
  PPCContext* ctx = nullptr;
};

struct Snapshot {
  bool valid = false;
  std::vector<Region> regions;
  std::vector<HostThread> host;
  std::vector<ThreadCapture> threads;
  std::vector<KernelThread*> all_parked;  // every thread parked at capture, captured or not
  std::vector<u8> objects;
  std::vector<std::pair<BaseHeap*, BaseHeap::PageState>> heaps;
  std::vector<u8> gfx_state, gfx_pages;
} g_snap;

mach_port_t PortOf(KernelThread& thread) {
  return thread.GetThread() ? mach_port_t(thread.GetThread()->GetSystemID()) : MACH_PORT_NULL;
}

void CollectRegions(BaseHeap* heap, u32 space, const u8* membase, std::vector<Region>& out) {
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
    }
    addr += size;
  }
}

constexpr u32 kVirtualHeaps[] = {0x00000000, 0x40000000, 0x80000000, 0x90000000};
// Views over the physical heap with page tables of their own.
constexpr u32 kViewHeaps[] = {0xA0000000, 0xC0000000, 0xE0000000};

// A thread suspended while blocked in the kernel still owns that kernel wait: thread_set_state alone
// is overwritten when the wait finishes (x0/x1/cpsr, pc-4 on ERESTART), and the wait may never finish.
// So a rewind first thread_aborts the wait, points the thread at a user-space spin stub, lets it run
// there, suspends it again (no kernel wait in flight now) and only then installs the captured state.
// The leading nop absorbs a pc-4 restart adjustment applied to the stub.
extern "C" void rex_savepoint_spin_stub();
__asm__(
    ".text\n"
    ".p2align 2\n"
    "  nop\n"
    ".globl _rex_savepoint_spin_stub\n"
    "_rex_savepoint_spin_stub:\n"
    "  mov w9, #1\n"
    "  stlr w9, [x19]\n"
    "1: yield\n"
    "  b 1b\n");

bool AtSyscall(mach_port_t port, const arm_thread_state64_t& gp) {
  const u64 pc = arm_thread_state64_get_pc(gp);
  if (pc < 4) {
    return false;
  }
  u32 insn = 0;
  std::memcpy(&insn, reinterpret_cast<const void*>(pc - 4), 4);
  if (insn != 0xD4001001u) {  // svc #0x80
    return false;
  }
  thread_basic_info_data_t info{};
  mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
  if (thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &n) !=
      KERN_SUCCESS) {
    return false;
  }
  return info.run_state == TH_STATE_WAITING;
}

// The thread is Mach-suspended on entry and on success. False when it never reached the stub.
bool DetachFromKernelWait(mach_port_t port, const arm_thread_state64_t& base) {
  alignas(8) static std::atomic<u32> flags[512];
  static std::atomic<u32> next{0};
  auto& flag = flags[next.fetch_add(1) % 512];
  flag.store(0);
  arm_thread_state64_t st = base;
  arm_thread_state64_set_pc_fptr(st, reinterpret_cast<void*>(&rex_savepoint_spin_stub));
  st.__x[19] = reinterpret_cast<u64>(&flag);
  thread_abort(port);
  if (thread_set_state(port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st),
                       ARM_THREAD_STATE64_COUNT) != KERN_SUCCESS) {
    return false;
  }
  thread_resume(port);
  bool ok = false;
  for (int i = 0; i < 20000 && !(ok = flag.load(std::memory_order_acquire)); ++i) {
    usleep(50);
  }
  thread_suspend(port);
  return ok;
}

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
    if (heaps_idle) {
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
bool ParkedLocksFree() {
  const u64 gen = ++g_probe_req;
  semaphore_signal(g_probe_sem);
  for (int i = 0; i < 25 && g_probe_done.load() < gen; ++i) {
    usleep(1000);
  }
  return g_probe_done.load() >= gen;
}

std::vector<ThreadPin> ParkThreadsOnce() {
  std::vector<ThreadPin> parked;
  KernelThread* self = KernelThread::GetCallingThread();
  for (ThreadPin& pin : Registry().All()) {
    if (pin.GetThread() == self || !pin->GetThread()) {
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
std::vector<ThreadPin> ParkThreads(bool* busy) {
  *busy = false;
  StartProbe();
  const auto start = Clock::now();
  for (;;) {
    std::vector<ThreadPin> parked = ParkThreadsOnce();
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

// Frees between a capture and a rewind would leave the rewound host stacks pointing at freed
// blocks. Blocks reachable from the captured stacks (two levels) are never freed once captured;
// a bounded leak, so it stays on across any number of loads.
namespace defer_free {
std::atomic<bool> g_active{false};
std::atomic<u64> g_deferred{0}, g_deferred_bytes{0};
struct ZoneHooks {
  malloc_zone_t* zone = nullptr;
  void (*free_)(malloc_zone_t*, void*) = nullptr;
  void (*free_definite_size)(malloc_zone_t*, void*, size_t) = nullptr;
  void* (*realloc_)(malloc_zone_t*, void*, size_t) = nullptr;
  void (*batch_free)(malloc_zone_t*, void**, unsigned) = nullptr;
  void (*try_free_default)(malloc_zone_t*, void*) = nullptr;
};
ZoneHooks g_zones[16];
unsigned g_zone_count = 0;
ZoneHooks* Find(malloc_zone_t* z) {
  for (unsigned i = 0; i < g_zone_count; ++i) {
    if (g_zones[i].zone == z) {
      return &g_zones[i];
    }
  }
  return nullptr;
}
// Sorted, immutable once published. A new capture publishes a new set and leaks the old one: a
// free hook on another thread may still be searching it (one set per capture, a bounded leak).
std::atomic<const std::vector<uintptr_t>*> g_keep{new std::vector<uintptr_t>()};
inline bool Wanted(void* p) {
  auto* keep = g_keep.load(std::memory_order_acquire);
  return std::binary_search(keep->begin(), keep->end(), reinterpret_cast<uintptr_t>(p));
}
inline bool Defer(void* p) {
  if (!p || !g_active.load(std::memory_order_relaxed) || !Wanted(p)) {
    return false;
  }
  g_deferred.fetch_add(1, std::memory_order_relaxed);
  g_deferred_bytes.fetch_add(malloc_size(p), std::memory_order_relaxed);
  return true;
}
void HookFree(malloc_zone_t* z, void* p) {
  if (!Defer(p)) {
    Find(z)->free_(z, p);
  }
}
void HookFreeDefiniteSize(malloc_zone_t* z, void* p, size_t size) {
  if (!Defer(p)) {
    Find(z)->free_definite_size(z, p, size);
  }
}
void HookTryFreeDefault(malloc_zone_t* z, void* p) {
  if (!Defer(p)) {
    Find(z)->try_free_default(z, p);
  }
}
void HookBatchFree(malloc_zone_t* z, void** ptrs, unsigned n) {
  if (!g_active.load(std::memory_order_relaxed)) {
    return Find(z)->batch_free(z, ptrs, n);
  }
  for (unsigned i = 0; i < n; ++i) {
    if (!Defer(ptrs[i]) && ptrs[i]) {
      Find(z)->free_(z, ptrs[i]);
    }
  }
}
void* HookRealloc(malloc_zone_t* z, void* p, size_t size) {
  if (!p || !g_active.load(std::memory_order_relaxed) || !Wanted(p)) {
    return Find(z)->realloc_(z, p, size);
  }
  const size_t old = malloc_size(p);
  void* n = malloc_zone_malloc(z, size ? size : 1);
  if (n) {
    std::memcpy(n, p, old < size ? old : size);
    Defer(p);
  }
  return n;
}
// Heap block starts referenced from [lo, hi) (8-byte aligned words).
void ScanForBlocks(const u8* lo, const u8* hi, std::vector<uintptr_t>& out) {
  for (auto* w = reinterpret_cast<const uintptr_t*>((uintptr_t(lo) + 7) & ~uintptr_t(7));
       reinterpret_cast<const u8*>(w + 1) <= hi; ++w) {
    const uintptr_t v = *w;
    if (v < 0x100000000ull || v >= 0x0000800000000000ull || (v & 15)) {
      continue;
    }
    if (malloc_size(reinterpret_cast<void*>(v)) == 0) {
      continue;
    }
    out.push_back(v);
  }
}
void BuildKeepSet(const std::vector<std::pair<const u8*, const u8*>>& stacks) {
  std::vector<uintptr_t> level;
  for (auto& [lo, hi] : stacks) {
    ScanForBlocks(lo, hi, level);
  }
  std::sort(level.begin(), level.end());
  level.erase(std::unique(level.begin(), level.end()), level.end());
  std::vector<uintptr_t> all = level;
  for (int depth = 1; depth < 3 && !level.empty(); ++depth) {
    std::vector<uintptr_t> next;
    for (uintptr_t b : level) {
      size_t n = malloc_size(reinterpret_cast<void*>(b));
      n = std::min<size_t>(n, 1u << 20);
      ScanForBlocks(reinterpret_cast<const u8*>(b), reinterpret_cast<const u8*>(b) + n, next);
    }
    std::sort(next.begin(), next.end());
    next.erase(std::unique(next.begin(), next.end()), next.end());
    std::vector<uintptr_t> fresh;
    std::set_difference(next.begin(), next.end(), all.begin(), all.end(),
                        std::back_inserter(fresh));
    std::vector<uintptr_t> merged;
    std::merge(all.begin(), all.end(), fresh.begin(), fresh.end(), std::back_inserter(merged));
    all.swap(merged);
    level.swap(fresh);
  }
  g_keep.store(new std::vector<uintptr_t>(std::move(all)), std::memory_order_release);
}
void Install() {
  static bool installed = false;
  if (installed) {
    return;
  }
  installed = true;
  vm_address_t* zones = nullptr;
  unsigned count = 0;
  if (malloc_get_all_zones(mach_task_self(), nullptr, &zones, &count) != KERN_SUCCESS) {
    return;
  }
  const uintptr_t page = uintptr_t(getpagesize());
  for (unsigned i = 0; i < count && g_zone_count < 16; ++i) {
    auto* z = reinterpret_cast<malloc_zone_t*>(zones[i]);
    const uintptr_t lo = uintptr_t(z) & ~(page - 1);
    const uintptr_t hi = (uintptr_t(z + 1) + page - 1) & ~(page - 1);
    if (mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_READ | PROT_WRITE) != 0) {
      continue;
    }
    ZoneHooks& h = g_zones[g_zone_count++];
    h.zone = z;
    h.free_ = z->free;
    h.realloc_ = z->realloc;
    h.free_definite_size = z->free_definite_size;
    h.batch_free = z->batch_free;
    h.try_free_default = z->version >= 13 ? z->try_free_default : nullptr;
    z->free = HookFree;
    z->realloc = HookRealloc;
    if (h.free_definite_size) {
      z->free_definite_size = HookFreeDefiniteSize;
    }
    if (h.batch_free) {
      z->batch_free = HookBatchFree;
    }
    if (h.try_free_default) {
      z->try_free_default = HookTryFreeDefault;
    }
  }
}
}  // namespace defer_free

// In the same process every object stays where it is: the table puts back its saved state and
// keeps the live thread, module, file and XAM objects at their handles.
ObjectTable::StateHooks InProcessHooks() {
  ObjectTable::StateHooks hooks;
  hooks.save = [](KernelObject&, Writer&) { return true; };
  hooks.restore = [](ObjectType, Reader&) { return std::unique_ptr<KernelObject>(); };
  return hooks;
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
const std::vector<ThreadCapture>& CapturedThreads() {
  return g_snap.threads;
}
const std::vector<u8>& CapturedObjects() {
  return g_snap.objects;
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
    return st;  // the previous snapshot stays valid
  }
  for (ThreadPin& pin : parked) {
    if (pin->IsGuestThread() && pin->GetSuspendCount() != 0) {
      // shortcut: a guest-suspended thread waits inside its suspend machinery, which a load
      // cannot rebuild; save again once the title resumed it.
      ResumeAll(parked);
      st.error = std::format("busy (guest thread {:08X} is suspended; try again)",
                             pin->GetHandle());
      return st;
    }
  }
  const auto t1 = Clock::now();
  // The file writer looks at the parked threads first: a thread caught mid-wait means a retry,
  // before anything is copied.
  if (while_parked) {
    if (std::string error = while_parked(); !error.empty()) {
      ResumeAll(parked);
      st.error = error;
      return st;
    }
  }
  g_snap = Snapshot{};
  Writer objects;
  if (std::string error = Table().SaveState(objects, InProcessHooks()); !error.empty()) {
    ResumeAll(parked);
    st.error = error;
    return st;
  }
  g_snap.objects = std::move(objects.bytes);
  if (!CallGraphicsHook(0, g_snap.gfx_state, g_snap.gfx_pages)) {
    ResumeAll(parked);
    st.error = "the GPU state was not saved (no Metal save point hook)";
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
  for (ThreadPin& pin : parked) {
    g_snap.all_parked.push_back(pin.GetThread());
  }
  for (ThreadPin& pin : parked) {
    HostThread ts;
    ts.port = PortOf(*pin);
    mach_msg_type_number_t gp_count = ARM_THREAD_STATE64_COUNT;
    mach_msg_type_number_t neon_count = ARM_NEON_STATE64_COUNT;
    if (thread_get_state(ts.port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&ts.gp),
                         &gp_count) != KERN_SUCCESS ||
        thread_get_state(ts.port, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&ts.neon),
                         &neon_count) != KERN_SUCCESS) {
      continue;
    }
    ts.in_syscall = AtSyscall(ts.port, ts.gp);
    const u64 sp = arm_thread_state64_get_sp(ts.gp);
    const u64 top = reinterpret_cast<u64>(pthread_get_stackaddr_np(pthread_from_mach_thread_np(ts.port)));
    if (sp == 0 || sp >= top || top - sp > (64u << 20)) {
      continue;
    }
    ts.stack_lo = sp - 256;  // the red zone
    ts.stack.assign(reinterpret_cast<u8*>(ts.stack_lo), reinterpret_cast<u8*>(top));
    ThreadCapture tc;
    tc.thread = pin.GetThread();
    tc.port = ts.port;
    tc.gp.assign(reinterpret_cast<u8*>(&ts.gp), reinterpret_cast<u8*>(&ts.gp + 1));
    tc.neon.assign(reinterpret_cast<u8*>(&ts.neon), reinterpret_cast<u8*>(&ts.neon + 1));
    if (ThreadState* state = pin->GetThreadState()) {
      ts.ctx = state->GetContext();
      tc.ctx.assign(reinterpret_cast<u8*>(ts.ctx), reinterpret_cast<u8*>(ts.ctx + 1));
    }
    g_snap.threads.push_back(std::move(tc));
    ts.thread = std::move(pin);
    g_snap.host.push_back(std::move(ts));
  }
  g_snap.valid = true;
  defer_free::g_active.store(false);
  defer_free::Install();
  {
    std::vector<std::pair<const u8*, const u8*>> stacks;
    for (const HostThread& ts : g_snap.host) {
      stacks.emplace_back(ts.stack.data(), ts.stack.data() + ts.stack.size());
    }
    defer_free::BuildKeepSet(stacks);
  }
  defer_free::g_active.store(true);
  const auto t2 = Clock::now();
  for (KernelThread* thread : g_snap.all_parked) {
    thread_resume(PortOf(*thread));
  }
  parked.clear();
  st.threads = u32(g_snap.threads.size());
  st.park_ms = Ms(t0, t1);
  st.work_ms = Ms(t1, t2);
  st.ok = st.error.empty();
  return st;
}

Stats RewindInProcess() {
  Stats st;
  if (!g_snap.valid) {
    st.error = "no savepoint (send savepoint save first)";
    return st;
  }
  GuestAddressSpace& mem = Memory();
  const auto t0 = Clock::now();
  bool busy = false;
  std::vector<ThreadPin> parked = ParkThreads(&busy);
  if (busy) {
    st.error = "busy (a game thread kept holding a host lock; try again)";
    return st;
  }
  const auto t1 = Clock::now();
  CallGraphicsHook(2, g_snap.gfx_state, g_snap.gfx_pages);  // hold interrupts
  {
    Reader in{g_snap.objects};
    if (std::string error = Table().RestoreState(in, InProcessHooks()); !error.empty()) {
      CallGraphicsHook(3, g_snap.gfx_state, g_snap.gfx_pages);
      ResumeAll(parked);
      st.error = "objects: " + error;
      return st;
    }
  }
  // Pages committed at capture may be decommitted or read-only now (image pages, write watches):
  // make each run committed and writable, copy, then put the captured protection back.
  u32 failed_regions = 0;
  for (const Region& r : g_snap.regions) {
    u8* base = r.space == 0 ? mem.GetVirtualMembase() : mem.GetPhysicalMembase();
    BaseHeap* heap = r.space == 0 ? mem.LookupHeap(r.base) : mem.GetPhysicalHeap();
    std::vector<std::pair<u32, u32>> touched;
    bool failed = !heap;
    const u32 rw = kMemoryProtectRead | kMemoryProtectWrite;
    for (u64 a = r.base, end = u64(r.base) + r.size; !failed && a < end;) {
      HeapAllocation cur{};
      if (!heap->QueryRegionInfo(u32(a), &cur)) {
        failed = true;
        break;
      }
      const u32 run = cur.region_size ? cur.region_size : heap->GetPageSize();
      const u32 len = u32(std::min<u64>(run, end - a));
      if (!(cur.state & kMemoryAllocationCommit)) {
        failed = !heap->AllocFixed(u32(a), len, heap->GetPageSize(),
                                   kMemoryAllocationReserve | kMemoryAllocationCommit, rw);
        touched.emplace_back(u32(a), len);
      } else if ((cur.protect & rw) != rw) {
        failed = !heap->Protect(u32(a), len, rw);
        touched.emplace_back(u32(a), len);
      }
      a += len;
    }
    if (failed) {
      ++failed_regions;
      continue;
    }
    std::memcpy(base + r.base, r.data.data(), r.size);
    for (auto& [addr, len] : touched) {
      heap->Protect(addr, len, r.protect);
    }
    st.bytes += r.size;
  }
  for (auto& [heap, state] : g_snap.heaps) {
    heap->RestorePageState(state);
  }
  {
    std::vector<u8> state = g_snap.gfx_state, pages = g_snap.gfx_pages;
    CallGraphicsHook(1, state, pages);
  }
  st.regions = u32(g_snap.regions.size());
  // A captured wait is reported as interrupted (restarting a captured cv wait reuses a stale
  // sequence and fails): BSD -> -1/EINTR via carry, Mach trap -> KERN_ABORTED.
  u32 restored = 0;
  for (HostThread& ts : g_snap.host) {
    const bool was_parked = std::any_of(parked.begin(), parked.end(), [&](const ThreadPin& p) {
      return p.GetThread() == ts.thread.GetThread();
    });
    if (!was_parked || !DetachFromKernelWait(ts.port, ts.gp)) {
      continue;
    }
    std::memcpy(reinterpret_cast<void*>(ts.stack_lo), ts.stack.data(), ts.stack.size());
    if (ts.ctx) {
      const auto& saved = g_snap.threads[size_t(&ts - g_snap.host.data())].ctx;
      std::memcpy(ts.ctx, saved.data(), saved.size());
    }
    arm_thread_state64_t gp = ts.gp;
    if (ts.in_syscall) {
      if (int64_t(gp.__x[16]) > 0) {
        gp.__x[0] = 4;
        gp.__cpsr |= 1u << 29;
      } else {
        gp.__x[0] = 14;
      }
    }
    if (thread_set_state(ts.port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&gp),
                         ARM_THREAD_STATE64_COUNT) != KERN_SUCCESS ||
        thread_set_state(ts.port, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&ts.neon),
                         ARM_NEON_STATE64_COUNT) != KERN_SUCCESS) {
      continue;
    }
    ++restored;
  }
  CallGraphicsHook(3, g_snap.gfx_state, g_snap.gfx_pages);  // deliver held interrupts
  const auto t2 = Clock::now();
  // Threads made after the capture have no saved state and their guest memory is gone: they stay
  // suspended for good rather than run against rewound memory.
  u32 left_parked = 0;
  for (ThreadPin& pin : parked) {
    if (std::find(g_snap.all_parked.begin(), g_snap.all_parked.end(), pin.GetThread()) ==
        g_snap.all_parked.end()) {
      ++left_parked;
      continue;
    }
    thread_resume(PortOf(*pin));
  }
  REXSYS_INFO("[savepoint] rewind: {} threads restored, {} made after the capture left parked, "
              "{} regions not restored",
              restored, left_parked, failed_regions);
  st.threads = restored;
  st.park_ms = Ms(t0, t1);
  st.work_ms = Ms(t1, t2);
  st.ok = failed_regions == 0;
  if (!st.ok) {
    st.error = std::format("{} guest regions could not be restored", failed_regions);
  }
  return st;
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
}  // namespace

void AtSafePoint(u32 frame) {
  if (!g_requested.load(std::memory_order_acquire)) {
    return;
  }
  int op;
  std::string path;
  {
    std::lock_guard lock(g_mutex);
    op = g_op;
    path = g_path;
  }
  std::string reply;
  if (op == 3) {
    reply = WriteFile(path, frame);
  } else {
    const Stats st = op == 1 ? CaptureInProcess() : RewindInProcess();
    if (!st.ok) {
      reply = "error " + st.error;
    } else if (op == 1) {
      reply = std::format("ok save frame={} mb={} ms={:.1f} threads={}", frame, st.bytes >> 20,
                          st.park_ms + st.work_ms, st.threads);
    } else {
      reply = std::format("ok load frame={} ms={:.1f} threads={}", frame, st.park_ms + st.work_ms,
                          st.threads);
    }
  }
  {
    std::lock_guard lock(g_mutex);
    g_reply = reply;
    g_done = true;
    g_requested.store(false, std::memory_order_release);
  }
  g_cv.notify_all();
}

std::string Control(std::string_view op, u32 timeout_ms) {
  int code = 0;
  std::string path;
  if (op == "save") {
    code = 1;
  } else if (op == "load") {
    code = 2;
  } else if (op.starts_with("file ") || op.starts_with("save ")) {  // gate.py save sends "save PATH"
    code = 3;
    path = std::string(op.substr(5));
  } else {
    return "error usage: savepoint save|load|file PATH|save PATH (a file loads at launch: "
           "--load_savepoint)";
  }
  if (!TitleState::GetActive()) {
    return "error no title is running";
  }
  std::lock_guard control(g_control_mutex);
  std::unique_lock lock(g_mutex);
  g_op = code;
  g_path = path;
  g_done = false;
  g_requested.store(true, std::memory_order_release);
  if (!g_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [] { return g_done; })) {
    g_requested.store(false, std::memory_order_release);
    return "error timeout (no command-processor safe point; is the game rendering?)";
  }
  return g_reply;
}

}  // namespace rex::kernel::savepoint
