// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_serialize_mac.cpp
 * @brief       Savepoint file serialization: modules, thread records, kernel state, and WriteFile (macOS)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <libunwind.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rex/chrono.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/game_patches.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_state.h>
#include <rex/logging/log_category.h>
#include <rex/memory/virtual_memory.h>
#include <rex/ppc/context.h>
#include <rex/string/text.h>
#include <rex/xam/content_manager.h>

#include "kernel/apu.h"
#include "kernel/dispatcher.h"
#include "kernel/notification_broadcaster.h"
#include "kernel/object_table.h"
#include "kernel/rexkernel_module.h"
#include "kernel/savepoint/module_state.h"
#include "kernel/savepoint/restored_thread_suspensions_mac.h"
#include "kernel/savepoint/savepoint_internal.h"
#include "kernel/savepoint/savepoint_internal_mac.h"
#include "kernel/savepoint/slot_writer.h"
#include "kernel/savepoint/state_stream.h"
#include "kernel/thread_registry.h"
#include "kernel/title_state.h"
#include "kernel/xma/decoder.h"

extern "C" uintptr_t __stack_chk_guard;  // libsystem_c, shared by every image in the process

namespace rex::kernel::savepoint {

bool SavedModules::Capture(ModuleRegistry& registry, ObjectTable& table) {
  executable = registry.GetExecutable().value_or(0);
  kernel = registry.GetKernelModules();
  user = registry.GetUserModules();
  for (X_HANDLE handle : user) {
    auto module = table.Get<ModuleObject>(handle);
    if (!module || module->path.empty()) {
      return false;
    }
    user_paths.push_back(module->path);
  }
  return true;
}

void SavedModules::Write(Writer& out) const {
  out.Put(executable);
  out.Put(u32(kernel.size()));
  for (X_HANDLE handle : kernel) {
    out.Put(handle);
  }
  out.Put(u32(user.size()));
  for (size_t i = 0; i < user.size(); ++i) {
    out.Put(user[i]);
    out.Str(user_paths[i]);
  }
}

bool SavedModules::Read(Reader& in) {
  executable = in.Get<X_HANDLE>();
  const u32 kernel_count = in.Get<u32>();
  if (!in.ok || kernel_count > 4096) {
    return false;
  }
  kernel.resize(kernel_count);
  for (X_HANDLE& handle : kernel) {
    handle = in.Get<X_HANDLE>();
  }
  const u32 user_count = in.Get<u32>();
  if (!in.ok || user_count > 4096) {
    return false;
  }
  user.resize(user_count);
  user_paths.resize(user_count);
  for (size_t i = 0; i < user.size(); ++i) {
    user[i] = in.Get<X_HANDLE>();
    user_paths[i] = in.Str();
    if (!in.ok || !user[i] || user_paths[i].empty()) {
      return false;
    }
  }
  return true;
}

std::string SavedModules::Prepare(
    ModuleRegistry& registry, ObjectTable& table, rex::xam::IContentManager& content,
    const std::vector<rex::xam::OpenPackageRecord>& packages) const {
  content.RestoreOpenPackages(packages);
  // The loader writes guest image and loader-entry memory. Do this before replacing
  // guest memory, and let the snapshot supply the DLL's initialized guest state.
  const auto current = registry.GetUserModules();
  const auto wanted = [&](std::string_view path) {
    return std::ranges::any_of(user_paths, [&](const std::string& saved) {
      return rex::string::utf8_equal_case(path, saved);
    });
  };
  for (auto it = current.rbegin(); it != current.rend(); ++it) {
    if (auto live = table.Get<ModuleObject>(*it); live && !wanted(live->path)) {
      registry.UnloadUserModule(*it, false);
    }
  }
  for (const std::string& path : user_paths) {
    if (registry.FindUserModule(path)) {
      continue;
    }
    if (auto loaded = registry.LoadUserModule(path, false); !loaded) {
      return std::format("module {} did not load: {}", path, loaded.error().message);
    }
  }
  return {};
}

bool SavedModules::Rebind(ModuleRegistry& registry, ObjectTable& table) {
  const auto has_type = [&](X_HANDLE handle, ModuleType type) {
    auto module = table.Get<ModuleObject>(handle);
    return module && module->type == type;
  };
  if ((executable && !has_type(executable, ModuleType::kUser)) ||
      !std::ranges::all_of(kernel, [&](X_HANDLE handle) {
        return has_type(handle, ModuleType::kKernel);
      })) {
    return false;
  }
  for (size_t i = 0; i < user.size(); ++i) {
    auto module = table.Get<ModuleObject>(user[i]);
    if (!module || module->type != ModuleType::kUser ||
        !rex::string::utf8_equal_case(module->path, user_paths[i])) {
      return false;
    }
  }
  registry.RestoreHandles(executable, std::move(kernel), std::move(user));
  return true;
}

// A host function as {image file name, offset}: images load at another address next time.

void PutRec(Writer& out, const ThreadRec& rec) {
  out.Put(rec.handle);
  out.Put(rec.thread_id);
  out.Put(static_cast<u32>(rec.blocked));
  if (rec.blocked == ThreadBlockedKind::kUnstarted) return;
  out.Put(rec.self_suspend);
  if (rec.blocked == ThreadBlockedKind::kImportEntry) out.Str(rec.import);
  out.Put(&rec.gp, sizeof(rec.gp));
  out.Put(&rec.neon, sizeof(rec.neon));
  for (u64 v : {rec.band_lo, rec.band_top, rec.record, rec.ctx, rec.tls_lo, rec.tls_hi}) {
    out.Put(v);
  }
  out.Str({reinterpret_cast<const char*>(rec.ctx_bytes.data()), rec.ctx_bytes.size()});
  out.Str({reinterpret_cast<const char*>(rec.band.data()), rec.band.size()});
}

ThreadRec GetRec(Reader& in) {
  ThreadRec rec;
  rec.handle = in.Get<u32>();
  rec.thread_id = in.Get<u32>();
  const u32 raw_blocked = in.Get<u32>();
  if (!IsValidThreadBlockedKind(raw_blocked)) {
    in.ok = false;
    return rec;
  }
  rec.blocked = static_cast<ThreadBlockedKind>(raw_blocked);
  if (rec.blocked == ThreadBlockedKind::kUnstarted) return rec;
  rec.self_suspend = in.Get<u32>();
  if (rec.blocked == ThreadBlockedKind::kImportEntry) {
    rec.import = in.Str();
    if (!rec.import.starts_with("__imp__")) in.ok = false;
  }
  if (const u8* p = in.Take(sizeof(rec.gp))) {
    std::memcpy(&rec.gp, p, sizeof(rec.gp));
  }
  if (const u8* p = in.Take(sizeof(rec.neon))) {
    std::memcpy(&rec.neon, p, sizeof(rec.neon));
  }
  for (u64* v : {&rec.band_lo, &rec.band_top, &rec.record, &rec.ctx, &rec.tls_lo, &rec.tls_hi}) {
    *v = in.Get<u64>();
  }
  const std::string ctx = in.Str(), band = in.Str();
  rec.ctx_bytes.assign(ctx.begin(), ctx.end());
  rec.band.assign(band.begin(), band.end());
  if (rec.ctx_bytes.size() != sizeof(PPCContext) || rec.band_top - rec.band_lo != rec.band.size() ||
      rec.record < rec.band_lo || rec.record + 16 > rec.band_top) {
    in.ok = false;
  }
  return rec;
}

void PutSaveRecord(Writer& out, const KernelThread::SaveRecord& r) {
  for (u32 v : {r.thread_id, r.handle, r.guest_object, r.params.stack_size,
                r.params.xapi_thread_startup, r.params.start_address, r.params.start_context,
                r.params.creation_flags, r.params.title_process, r.scratch_address, r.scratch_size,
                r.tls_static_address, r.tls_dynamic_address, r.tls_slot_count, r.pcr_address,
                r.stack_alloc_base, r.stack_base, r.stack_limit}) {
    out.Put(v);
  }
  out.Put<u8>(r.main_thread);
  out.Put<i32>(r.priority);
  out.Str(r.name);
}

KernelThread::SaveRecord GetSaveRecord(Reader& in) {
  KernelThread::SaveRecord r;
  for (u32* v : {&r.thread_id, &r.handle, &r.guest_object, &r.params.stack_size,
                 &r.params.xapi_thread_startup, &r.params.start_address, &r.params.start_context,
                 &r.params.creation_flags, &r.params.title_process, &r.scratch_address,
                 &r.scratch_size, &r.tls_static_address, &r.tls_dynamic_address,
                 &r.tls_slot_count, &r.pcr_address, &r.stack_alloc_base, &r.stack_base,
                 &r.stack_limit}) {
    *v = in.Get<u32>();
  }
  r.main_thread = in.Get<u8>();
  r.priority = in.Get<i32>();
  r.name = in.Str();
  return r;
}


ObjectTable::StateHooks FileSaveHooks() {
  ObjectTable::StateHooks hooks;
  hooks.save = [](KernelObject& object, Writer& out) -> bool {
    switch (object.GetType()) {
      case ObjectType::kThread: {
        ThreadPin pin = Registry().Find(std::get<ThreadRef>(object.data).thread_id);
        if (!pin || !pin->IsGuestThread()) {
          out.Put<u8>(kHostThread);  // the engine's own: the next process makes its own
        } else if (pin->IsExiting()) {
          out.Put<u8>(kExitedThread);
        } else {
          out.Put<u8>(kGuestThread);
          PutSaveRecord(out, pin->GetSaveRecord());
        }
        return true;
      }
      case ObjectType::kFile: {
        auto& file = std::get<FileObject>(object.data);
        PutRootedPath(out, State().GetUserDataRoot(),
                      rex::string::to_path(file.GetAbsolutePath()));
        out.Put(static_cast<u32>(file.file->GetAccess()));
        out.Put(file.GetPosition());
        out.Put<u8>(file.is_synchronous);
        return true;
      }
      case ObjectType::kModule: {
        const auto& module = std::get<ModuleObject>(object.data);
        out.Put(static_cast<u8>(module.type));
        out.Str(module.path);
        out.Put(module.hmodule_ptr);
        out.Put(module.user.guest_xex_header);
        out.Put(u32(module.user.dependencies.size()));
        for (X_HANDLE handle : module.user.dependencies) {
          out.Put(handle);
        }
        return !module.path.empty();
      }
      case ObjectType::kXAM: {
        const IXAMObject& body = *std::get<XAMObject>(object.data).body;
        std::vector<u8> state;
        if (!body.SaveState(state)) {
          REXSYS_ERROR("[savepoint] XAM object with tag {:08X} cannot be saved", body.GetTag());
          return false;  // host state no restore rebuilds (sockets)
        }
        out.Put(body.GetTag());
        out.Str(std::string_view(reinterpret_cast<const char*>(state.data()), state.size()));
        return true;
      }
      default:
        return false;
    }
  };
  return hooks;
}


std::string WriteFile(const std::string& path, u32 frame) {
  // A title in the VM keeps no guest state in host frames: its threads are held at their next
  // import, which a load calls again.
  const bool vm = VmResume() != nullptr;
  struct VdSwapCaptureGuard {
    VdSwapCaptureGuard() { HoldVdSwapSafePoint(); }
    ~VdSwapCaptureGuard() {
      ReleaseVmPark();
      ReleaseVdSwapSafePoint();
    }
  } vd_swap_capture_guard;
  auto& registry = static_cast<ModuleRegistry&>(State().GetModuleRegistry());
  if (!registry.TryBeginSavepoint()) {
    return "error busy (a module load or unload is in progress; try again)";
  }
  const rex::ScopeGuard module_fence([&] { registry.EndSavepoint(); });
  u8 uuid[16];
  if (!BuildUuid(uuid)) {
    return "error the executable has no UUID";
  }
  const auto images = GetNativeImages(registry);
  std::vector<ThreadRec> recs;
  std::vector<patches::GuestVariableBackup> guest_variables;
  Writer kernel;
  SavedModules modules;
  std::vector<rex::xam::OpenPackageRecord> packages;
  std::vector<CacheFile> cache_files;
  const bool has_cache_root = !State().GetUserDataRoot().empty();
  Head head{};
  int tries = 0;
  int forced = 0;  // threads saved while running game code (retries ran out): their load may fail
  std::string last_error;
  const auto retry_start = Clock::now();
  APU* apu = State().GetAPU();
  const bool apu_was_paused = apu && apu->IsPaused();
  // Park the audio worker before CaptureInProcess suspends every registry thread. If we pause
  // from its while_parked hook, SetPaused waits for a worker that is already Mach-suspended.
  if (apu && !apu_was_paused && !apu->SetPaused(true)) {
    return "error busy (the audio worker stayed in a game callback; try again)";
  }
  // Only now: the audio callback may wait on a guest lock that a parked thread holds.
  if (vm) RequestVmPark();
  auto analyze = [&]() -> std::string {
    recs.clear();
    kernel = {};
    bool nudged = false;
    if (Registry().HasGuestFibers()) {
      return "the title made fibers of its own (not saved yet)";
    }
    constexpr const char* kAbandoned = "busy (the analysis ran out of time; try again)";
    std::vector<u32> guest_ports;  // VM: the threads this save keeps
    for (ThreadPin& pin : Registry().All()) {
      KernelThread& thread = *pin;
      if (!thread.IsGuestThread() || thread.IsExiting()) {
        continue;
      }
      if (AnalysisAbandoned()) return kAbandoned;  // the threads run again: no stack walks
      if (!thread.IsRunning() && (thread.GetCreationParams()->creation_flags & kXCreateSuspended) &&
          thread.GetSuspendCount() != 0) {
        // The restored guest KTHREAD already carries the suspend count. Save no host startup stack.
        ThreadRec rec;
        rec.handle = thread.GetHandle();
        rec.thread_id = thread.GetThreadID();
        rec.blocked = ThreadBlockedKind::kUnstarted;
        recs.push_back(std::move(rec));
        continue;
      }
      if (!thread.IsRunning() || !thread.GetThread() || !thread.GetThreadState()) {
        return std::format("guest thread {:08X} has not started", thread.GetHandle());
      }
      const mach_port_t port = mach_port_t(thread.GetThread()->GetSystemID());
      guest_ports.push_back(port);
      arm_thread_state64_t gp{};
      arm_neon_state64_t neon{};
      mach_msg_type_number_t gp_count = ARM_THREAD_STATE64_COUNT;
      mach_msg_type_number_t neon_count = ARM_NEON_STATE64_COUNT;
      if (thread_get_state(port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&gp),
                           &gp_count) != KERN_SUCCESS ||
          thread_get_state(port, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&neon),
                           &neon_count) != KERN_SUCCESS) {
        return std::format("thread {:08X}: no register state", thread.GetHandle());
      }
      ThreadRec rec;
      std::string error;
      if (vm) {
        VmThreadMark* mark = nullptr;
        if (!FindVmThreadMark(port, mark)) {
          return "busy (a VM thread was stopped while it registered; try again)";
        }
        error = mark ? AnalyzeVmThread(thread.GetHandle(), port, gp, neon, *mark,
                                       thread.GetThreadState()->GetContext(), rec)
                     : "not running guest code in the VM";
      } else {
        error = AnalyzeThread(thread.GetHandle(), port, gp, neon,
                              thread.GetThreadState()->GetContext(), images, rec);
      }
      // A thread busy in engine code the game called directly (an MMIO write that decodes audio)
      // runs alone a little at a time until it is back in game code or waiting.
      for (int nudge = 0; nudge < 100 && error.starts_with("inside engine code"); ++nudge) {
        if (AnalysisAbandoned()) return kAbandoned;
        nudged = true;
        thread_resume(port);
        usleep(300);
        thread_suspend(port);
        gp_count = ARM_THREAD_STATE64_COUNT;
        neon_count = ARM_NEON_STATE64_COUNT;
        if (thread_get_state(port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&gp),
                             &gp_count) != KERN_SUCCESS ||
            thread_get_state(port, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&neon),
                             &neon_count) != KERN_SUCCESS) {
          return std::format("thread {:08X}: no register state", thread.GetHandle());
        }
        rec = {};
        error = AnalyzeThread(thread.GetHandle(), port, gp, neon,
                              thread.GetThreadState()->GetContext(), images, rec);
      }
      // A thread running game code has caller-saved registers with host pointers a load cannot
      // move: retry for a moment where it waits, at most 60 tries or 15 s (tries too: a stopped
      // process must not end the retries). A native wait still blocked in the kernel is accepted
      // at once; waiting longer would resume it the same way.
      const bool settled = rec.blocked == ThreadBlockedKind::kImportBl ||
                           rec.blocked == ThreadBlockedKind::kImportEntry ||
                           rec.blocked == ThreadBlockedKind::kGuestPoll ||
                           rec.blocked == ThreadBlockedKind::kVmImport ||
                           (rec.blocked == ThreadBlockedKind::kNativeWait && StillWaiting(port, gp));
      if (error.empty() && !settled && tries < 75 &&
          Clock::now() - retry_start < std::chrono::seconds(15)) {
        error = (rec.blocked != ThreadBlockedKind::kRunning) ? "woken in a native wait" : "running in game code";
      }
      if (error.empty() && thread.IsSelfSuspendWaiting()) {
        rec.self_suspend = 1;
        if (rec.blocked != ThreadBlockedKind::kImportBl && rec.blocked != ThreadBlockedKind::kImportEntry &&
            rec.blocked != ThreadBlockedKind::kVmImport) {
          error = "suspended itself outside an import call";
        }
      }
      if (!error.empty()) {
        return std::format("thread {:08X} ({}): {}", thread.GetHandle(), thread.GetName(), error);
      }
      if (!settled) {
        ++forced;
        REXSYS_WARN("[savepoint] save: thread {:08X} ({}) saved while {} after {} tries; this save may not load",
                    thread.GetHandle(), thread.GetName(),
                    (rec.blocked != ThreadBlockedKind::kRunning) ? "woken in a native wait" : "running in game code", tries);
      }
      rec.handle = thread.GetHandle();
      rec.thread_id = thread.GetThreadID();
      {
        std::pair<u64, u64> tls_block;
        if (LookupTlsBlock(rec.thread_id, tls_block)) {
          rec.tls_lo = tls_block.first;
          rec.tls_hi = tls_block.second;
        }
      }
      recs.push_back(std::move(rec));
    }
    if (AnalysisAbandoned()) return kAbandoned;
    if (vm) {
      if (std::string busy = VmEngineThreadInGuestCode(guest_ports); !busy.empty()) return busy;
    }
    if (nudged && !ParkedLocksFree()) {
      return "busy (a thread that ran alone took a host lock)";
    }
    head.membase = reinterpret_cast<u64>(Memory().GetVirtualMembase());
    head.ticks = rex::Clock::QueryGuestTickCount();
    head.time_base = rex::Clock::GetGuestSystemTimeBase();
    head.guard = u64(__stack_chk_guard);
    head.dpc_head = static_cast<Dispatcher&>(State().GetDPCQueue()).GetDPCListHead();
    head.gfx_interrupt = State().GetFunctionDispatcher()->GetGraphicsInterrupt();
    packages = State().GetContentManager().SaveOpenPackages();
    if (!modules.Capture(static_cast<ModuleRegistry&>(State().GetModuleRegistry()), Table())) {
      return "a loaded module has no path";
    }
    // Procedure thunks hold host function pointers: saved as {image, offset}.
    const auto pools = State().GetFunctionDispatcher()->SaveThunks();
    kernel.Put(u32(pools.size()));
    for (const auto& pool : pools) {
      kernel.Put(pool.code_base);
      kernel.Put(pool.next_thunk_address);
      kernel.Put(u32(pool.free_thunks.size()));
      for (u32 a : pool.free_thunks) {
        kernel.Put(a);
      }
      kernel.Put(u32(pool.thunks.size()));
      for (const auto& [addr, func] : pool.thunks) {
        std::string image;
        u64 offset = 0;
        if (!FuncToFile(reinterpret_cast<const void*>(func), image, offset)) {
          return std::format("procedure thunk {:08X} points outside every image", addr);
        }
        kernel.Put(addr);
        kernel.Str(image);
        kernel.Put(offset);
      }
    }
    std::string error;
    kernel.Block([&] { error = Table().SaveState(kernel, FileSaveHooks()); });
    if (!error.empty()) {
      return error;
    }
    const auto listeners =
        static_cast<NotificationBroadcaster&>(State().GetNotificationBroadcaster()).Save();
    kernel.Put(u32(listeners.listeners.size()));
    for (u32 a : listeners.listeners) {
      kernel.Put(a);
    }
    kernel.Put<u8>(listeners.has_notified_startup);
    kernel.Put(listeners.signed_in_user_mask);
    const auto clients = State().GetAPU() ? State().GetAPU()->SaveClients()
                                          : std::vector<APU::ClientRecord>{};
    kernel.Put(u32(clients.size()));
    for (const auto& c : clients) {
      kernel.Put(c);
    }
    kernel.Put<u8>(apu ? 1 : 0);
    if (apu) {
      XMADecoder::SavepointState state;
      const bool captured = apu->GetXMADecoder().CaptureSavepoint(state);
      if (!captured) return "XMA decoder did not park for save point capture";
      kernel.Put(u32(state.registers.size()));
      kernel.Put(state.registers.data(), state.registers.size() * sizeof(state.registers[0]));
      kernel.Put(u32(state.context_bitmap.size()));
      kernel.Put(state.context_bitmap.data(), state.context_bitmap.size() * sizeof(u64));
      kernel.Put(u32(state.contexts.size()));
      kernel.Put(state.contexts.data(), state.contexts.size() * sizeof(state.contexts[0]));
    }
    guest_variables = patches::CaptureGuestVariableBackups();
    error = CaptureCacheFiles(State().GetUserDataRoot(), cache_files);
    if (!error.empty()) {
      return error;
    }
    return {};
  };
  const auto t0 = Clock::now();
  Stats st;
  // A thread caught between a wake-up and its return is in transit for microseconds: try again,
  // up to 20 s (the analysis accepts running threads after 15 s). At least one try runs after the
  // 15 s mark: a process stopped from outside (SIGSTOP) can jump past 20 s between two tries.
  // A VM title is never saved running: its threads reach the park within a frame, so it gives up
  // after 2 s instead of holding the game.
  bool tried_late = false;
  const auto more = [&] {
    const auto elapsed = Clock::now() - retry_start;
    return vm ? elapsed < std::chrono::seconds(2)
              : elapsed < std::chrono::seconds(20) || !tried_late;
  };
  for (tries = 1; tries == 1 || more(); ++tries) {
    tried_late = Clock::now() - retry_start >= std::chrono::seconds(15);
    forced = 0;
    st = CaptureInProcess(analyze);
    if (st.error.starts_with("the GPU")) break;
    if (st.ok || st.error.starts_with("busy") || st.error.starts_with("the title")) {
      if (st.ok || tries >= 10) {
        break;
      }
    }
    last_error = st.error;
    std::this_thread::sleep_for(std::chrono::milliseconds(vm ? 5 : 30));
  }
  if (apu && !apu_was_paused) apu->SetPaused(false);
  if (!st.ok) {
    return std::format("error {} (after {} tries)", st.error, tries);
  }
  const auto t1 = Clock::now();

  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
  SavepointSlotWriter writer(path);
  std::FILE* file = writer.file();
  if (!file) {
    return "error cannot open save slot for writing " + path;
  }
  bool ok = true;
  auto put = [&](const void* data, size_t size) {
    ok = ok && std::fwrite(data, 1, size, file) == size;
  };
  auto put8 = [&](u8 v) { put(&v, 1); };
  auto put32 = [&](u32 v) { put(&v, 4); };
  Writer header;
  header.Put(kMagic, 8);
  header.Put(kVersion);
  header.Put(uuid, 16);
  header.Put(head);
  modules.Write(header);
  header.Put(u32(packages.size()));
  for (const auto& package : packages) {
    header.Str(package.root_name);
    header.Put(package.device_index);
    PutRootedPath(header, State().GetUserDataRoot(), rex::string::to_path(package.package_path));
    header.Put(package.data);
    header.Put(package.license);
  }
  header.Put(u32(images.size()));
  for (const NativeImage& image : images) {
    header.Str(image.name);
    header.Put(image.base);
  }
  const auto& heaps = CapturedHeaps();
  header.Put(u32(heaps.size()));
  for (const auto& [heap, state] : heaps) {
    header.Put(heap->GetHeapBase());
    header.Put<u8>(heap == Memory().GetPhysicalHeap());
    header.Put(state.unreserved_page_count);
    header.Put(u32(state.pages.size()));
    header.Put(state.pages.data(), state.pages.size() * 8);
  }
  put(header.bytes.data(), header.bytes.size());
  const auto& regions = CapturedRegions();
  put32(u32(regions.size()));
  u64 bytes = 0;
  for (const Region& r : regions) {
    for (u32 v : {r.space, r.base, r.size, r.protect}) {
      put32(v);
    }
    put(r.data.data(), r.data.size());
    bytes += r.data.size();
  }
  const auto& gfx_state = CapturedGraphicsState();
  const auto& gfx_pages = CapturedGraphicsPages();
  put32(u32(gfx_state.size()));
  put(gfx_state.data(), gfx_state.size());
  put32(u32(gfx_pages.size()));
  put(gfx_pages.data(), gfx_pages.size());
  put32(u32(kernel.bytes.size()));
  put(kernel.bytes.data(), kernel.bytes.size());
  put8(has_cache_root ? 1 : 0);
  put32(u32(cache_files.size()));
  for (const CacheFile& cache : cache_files) {
    const std::string relative = rex::string::PathToUTF8(cache.relative_path);
    put32(u32(relative.size()));
    put(relative.data(), relative.size());
    put32(u32(cache.data.size()));
    put(cache.data.data(), cache.data.size());
  }
  Writer threads;
  threads.Put(u32(recs.size()));
  for (const ThreadRec& rec : recs) {
    PutRec(threads, rec);
  }
  if (!guest_variables.empty()) {
    WriteTaggedSection(threads, kGuestVariables, [&](Writer& sec) {
      sec.Put(u32(guest_variables.size()));
      for (const auto& value : guest_variables) {
        sec.Str(value.name);
        sec.Put(value.address);
        sec.Str({reinterpret_cast<const char*>(value.game_value.data()), value.game_value.size()});
        sec.Str({reinterpret_cast<const char*>(value.applied.data()), value.applied.size()});
      }
    });
  }
  threads.Put(kEnd);
  put(threads.bytes.data(), threads.bytes.size());
  if (!writer.Publish(ok)) {
    return "error writing " + path + " failed";
  }
  const auto t2 = Clock::now();
  return std::format(
      "ok file frame={} mb={} gpu_pages_kb={} capture_ms={:.1f} write_ms={:.1f} threads={} "
      "guest_threads={} kernel_kb={} tries={} forced={}",
      frame, bytes >> 20, gfx_pages.size() >> 10,
      std::chrono::duration<double, std::milli>(t1 - t0).count(),
      std::chrono::duration<double, std::milli>(t2 - t1).count(), st.threads, recs.size(),
      kernel.bytes.size() >> 10, tries, forced);
}


}  // namespace rex::kernel::savepoint
