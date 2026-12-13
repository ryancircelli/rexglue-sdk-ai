// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_file_mac.cpp
 * @brief       Save point files: written from a parked title, loaded by a fresh launch (macOS)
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
#include <memory>
#include <functional>
#include <mutex>
#include <limits>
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

#include <rex/kernel/game_patches.h>
#include <rex/chrono.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_state.h>
#include <rex/logging/log_category.h>
#include <rex/memory/virtual_memory.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/string/text.h>

#include "kernel/apu.h"
#include "kernel/dispatcher.h"
#include "kernel/notification_broadcaster.h"
#include "kernel/object_table.h"
#include "kernel/rexkernel_module.h"
#include "kernel/savepoint/frame_symbols.h"
#include "kernel/savepoint/module_state.h"
#include "kernel/savepoint/restored_thread_suspensions_mac.h"
#include "kernel/savepoint/savepoint_internal.h"
#include "kernel/savepoint/slot_writer.h"
#include "kernel/savepoint/state_stream.h"
#include "kernel/thread_registry.h"
#include "kernel/title_state.h"
#include "kernel/xma/decoder.h"
#include <rex/xam/content_manager.h>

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
bool FuncToFile(const void* f, std::string& image, u64& offset) {
  Dl_info info{};
  if (!dladdr(f, &info) || !info.dli_fname) {
    return false;
  }
  image = std::filesystem::path(info.dli_fname).filename().string();
  offset = reinterpret_cast<u64>(f) - reinterpret_cast<u64>(info.dli_fbase);
  return true;
}
const void* FuncFromFile(const std::string& image, u64 offset) {
  for (u32 i = 0; i < _dyld_image_count(); ++i) {
    const char* name = _dyld_get_image_name(i);
    if (!name || std::filesystem::path(name).filename() != image) {
      continue;
    }
    const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(i));
    const u64 base = reinterpret_cast<u64>(header);
    if (!header || header->magic != MH_MAGIC_64 || offset > std::numeric_limits<u64>::max() - base) {
      return nullptr;
    }
    const u64 address = base + offset;
    const auto* command = reinterpret_cast<const load_command*>(header + 1);
    for (u32 n = 0; n < header->ncmds; ++n) {
      if (command->cmd == LC_SEGMENT_64) {
        const auto* segment = reinterpret_cast<const segment_command_64*>(command);
        const u64 start = segment->vmaddr + _dyld_get_image_vmaddr_slide(i);
        if ((segment->initprot & VM_PROT_EXECUTE) && address >= start &&
            address - start < segment->vmsize) {
          return reinterpret_cast<const void*>(address);
        }
      }
      command = reinterpret_cast<const load_command*>(
          reinterpret_cast<const u8*>(command) + command->cmdsize);
    }
    return nullptr;
  }
  return nullptr;
}

namespace {

constexpr char kMagic[8] = {'R', 'E', 'X', 'S', 'P', '3', 0, 0};
constexpr u32 kVersion = 9;  // ThreadRec/body layout updates (self-suspend, kGuestPoll=5, GVAR).
constexpr u64 kArenaSize = 0x120000000ull;  // the virtual view, then the physical one at +4 GB
constexpr u32 kEnd = 0x21444E45;            // "END!"
constexpr u32 kGuestVariables = 0x52415647;  // "GVAR"
constexpr u32 kRW = kMemoryProtectRead | kMemoryProtectWrite;

using Clock = std::chrono::steady_clock;

// --- Build fingerprint ---------------------------------------------------------------------------
// A file holds host stacks and code addresses: it loads only into the same executable and engine.

bool ImageUuid(const mach_header_64* h, u8 out[16]) {
  auto* lc = reinterpret_cast<const load_command*>(h + 1);
  for (u32 i = 0; i < h->ncmds; ++i) {
    if (lc->cmd == LC_UUID) {
      std::memcpy(out, reinterpret_cast<const uuid_command*>(lc)->uuid, 16);
      return true;
    }
    lc = reinterpret_cast<const load_command*>(reinterpret_cast<const u8*>(lc) + lc->cmdsize);
  }
  return false;
}

}  // namespace

// The executable and its sibling libraries, including late-loaded game modules. The set of
// loaded images varies by launch, so read the UUIDs from disk.
bool BuildUuid(u8 out[16]) {
  std::memset(out, 0, 16);
  u8 uuid[16];
  if (!ImageUuid(reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0)), uuid)) {
    return false;
  }
  for (int k = 0; k < 16; ++k) {
    out[k] ^= uuid[k];
  }
  const auto dir = std::filesystem::path(_dyld_get_image_name(0)).parent_path();
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    const std::string file = entry.path().filename().string();
    if (!file.ends_with(".dylib")) {
      continue;
    }
    std::vector<u8> head(64 * 1024);
    FILE* f = std::fopen(entry.path().c_str(), "rb");
    if (!f) {
      continue;
    }
    head.resize(std::fread(head.data(), 1, head.size(), f));
    std::fclose(f);
    const auto* h = reinterpret_cast<const mach_header_64*>(head.data());
    if (head.size() < sizeof(*h) || h->magic != MH_MAGIC_64 ||
        sizeof(*h) + h->sizeofcmds > head.size() || !ImageUuid(h, uuid)) {
      continue;  // not a thin arm64 Mach-O
    }
    for (int k = 0; k < 16; ++k) {
      out[k] ^= uuid[k];
    }
  }
  return true;
}

namespace {

// --- The executable ------------------------------------------------------------------------------

template <typename F>
void ForEachSegment(u32 index, F&& f) {
  auto* h = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(index));
  auto* lc = reinterpret_cast<const load_command*>(h + 1);
  for (u32 i = 0; i < h->ncmds; ++i) {
    if (lc->cmd == LC_SEGMENT_64) {
      f(*reinterpret_cast<const segment_command_64*>(lc));
    }
    lc = reinterpret_cast<const load_command*>(reinterpret_cast<const u8*>(lc) + lc->cmdsize);
  }
}

struct NativeImage {
  std::string name;
  u64 base = 0;
  std::vector<std::pair<u64, u64>> code, data;
  bool child_has_tls = false;
};

NativeImage GetNativeImage(u32 index) {
  NativeImage image;
  image.name = std::filesystem::path(_dyld_get_image_name(index)).filename().string();
  image.base = reinterpret_cast<u64>(_dyld_get_image_header(index));
  const u64 slide = _dyld_get_image_vmaddr_slide(index);
  ForEachSegment(index, [&](const segment_command_64& segment) {
    const u64 address = segment.vmaddr + slide;
    if (segment.initprot & VM_PROT_EXECUTE) image.code.emplace_back(address, address + segment.vmsize);
    if (segment.initprot & VM_PROT_WRITE) image.data.emplace_back(address, address + segment.vmsize);
    if (index != 0) {
      const auto* section = reinterpret_cast<const section_64*>(&segment + 1);
      for (u32 i = 0; i < segment.nsects; ++i) {
        if ((section[i].flags & SECTION_TYPE) == S_THREAD_LOCAL_VARIABLES) {
          image.child_has_tls = true;
        }
      }
    }
  });
  return image;
}

std::vector<NativeImage> GetNativeImages(ModuleRegistry& modules) {
  std::unordered_set<const void*> headers{_dyld_get_image_header(0)};
  for (const void* anchor : modules.GetRecompiledImageAnchors()) {
    Dl_info info{};
    if (dladdr(anchor, &info)) headers.insert(info.dli_fbase);
  }
  std::vector<NativeImage> images;
  for (u32 index = 0; index < _dyld_image_count(); ++index) {
    if (headers.contains(_dyld_get_image_header(index))) {
      images.push_back(GetNativeImage(index));
    }
  }
  return images;
}

bool InRanges(u64 address, const std::vector<std::pair<u64, u64>>& ranges) {
  return std::ranges::any_of(ranges, [address](const auto& range) {
    return address >= range.first && address < range.second;
  });
}

// The executable's thread-local block for the calling thread, {lo, hi} ({0, 0} when it has none).
// Native game code keeps pointers into it in callee-saved registers: moved stacks map it.
std::pair<u64, u64> ExeTlsBlock() {
  struct Tlv {
    void* (*thunk)(Tlv*);
    unsigned long key, offset;
  };
  const u64 slide = u64(_dyld_get_image_vmaddr_slide(0));
  Tlv* first = nullptr;
  u64 size = 0;
  ForEachSegment(0, [&](const segment_command_64& seg) {
    auto* sect = reinterpret_cast<const section_64*>(&seg + 1);
    for (u32 k = 0; k < seg.nsects; ++k) {
      const u32 type = sect[k].flags & SECTION_TYPE;
      if (type == S_THREAD_LOCAL_VARIABLES && sect[k].size >= sizeof(Tlv) && !first) {
        first = reinterpret_cast<Tlv*>(sect[k].addr + slide);
      }
      if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) {
        size += sect[k].size;
      }
    }
  });
  if (!first || !size) {
    return {0, 0};
  }
  // dyld keeps other bits above the offset; the offset itself is the low 32.
  const u64 offset = first->offset & 0xFFFFFFFFull;
  if (offset >= size) {
    return {0, 0};
  }
  const u64 lo = reinterpret_cast<u64>(first->thunk(first)) - offset;
  return {lo, lo + size};
}

std::mutex g_tls_mutex;
std::unordered_map<u32, std::pair<u64, u64>> g_tls;  // guest thread id -> its block

// Switch jump tables sit inside their function's code. An old-image value inside a function on the
// thread's own call chain is such a pointer and moves with the image; other values in the image
// range stay (recompiled code's 64-bit guest sums share that range).
struct TextWindows {
  struct Range {
    u64 lo, hi;
    i64 delta;
  };
  explicit TextWindows(const std::vector<Range>& code) : code(code) {}
  const std::vector<Range>& code;
  std::vector<Range> windows;
  std::unordered_map<u64, i64> materialized;

  void Add(u64 old_pc) {
    const auto segment = std::ranges::find_if(code, [old_pc](const Range& range) {
      return old_pc >= range.lo && old_pc < range.hi;
    });
    if (segment == code.end()) return;
    const i64 delta = segment->delta;
    const u64 current_pc = old_pc + delta;
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(current_pc), &info) || !info.dli_saddr) return;
    const u64 current_start = reinterpret_cast<u64>(info.dli_saddr);
    if (current_pc < current_start || current_pc - current_start > 0x40000) return;
    const auto* instructions = reinterpret_cast<const u32*>(current_start);
    const size_t count = (current_pc - current_start) / sizeof(u32);
    for (size_t i = 1; i < count; ++i) {
      if (auto target = ResolveArm64PageAddress(current_start + (i - 1) * sizeof(u32),
                                               instructions[i - 1], instructions[i])) {
        Dl_info target_info{};
        if (dladdr(reinterpret_cast<const void*>(*target), &target_info) &&
            target_info.dli_fbase == info.dli_fbase) {
          materialized.emplace(*target - delta, delta);
        }
      }
    }
    const u64 start = current_start - delta;
    windows.push_back({start, std::min(start + 0x40000, segment->hi), delta});
  }

  u64 Relocate(u64 address, bool allow_entry) const {
    if (auto it = materialized.find(address); it != materialized.end()) return address + it->second;
    for (const Range& window : windows) {
      if (address >= window.lo && address < window.hi) return address + window.delta;
    }
    if (allow_entry) {
      for (const Range& range : code) {
        if (address < range.lo || address >= range.hi) continue;
        const u64 target = address + range.delta;
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(target), &info) &&
            reinterpret_cast<u64>(info.dli_saddr) == target) {
          return target;
        }
      }
    }
    return address;
  }
};

std::string Sym(u64 pc) {
  Dl_info info{};
  if (!dladdr(reinterpret_cast<void*>(pc), &info)) {
    return "?";
  }
  return info.dli_sname ? info.dli_sname : info.dli_fname ? info.dli_fname : "?";
}
bool InSystemLib(u64 pc) {
  Dl_info info{};
  return dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fname &&
         std::strncmp(info.dli_fname, "/usr/lib/system/", 16) == 0;
}

// --- Threads -------------------------------------------------------------------------------------
// A guest thread's host stack holds, oldest first: the engine's start frames (KernelThread::Execute
// and below), the recompiled-code frames (the band), and for a blocked thread an import call. The
// band is copied into the new thread's stack with its pointers moved (stack, guest arena, register
// file, game image); a blocked thread restarts at the `bl` into its import, so the wait is issued
// again. The oldest band frame returns into the park frame, which ends the thread as Execute does.
struct ThreadRec {
  static constexpr u32 kUnstarted = 3;  // created suspended, with no guest call stack yet
  static constexpr u32 kImportEntry = 4;  // import re-entered with its caller's frame
  static constexpr u32 kGuestPoll = 5;  // parked in rex_guest_poll, resumed right after the call
  X_HANDLE handle = 0;
  u32 thread_id = 0;  // the key: a closed handle's value can be reused by a later thread
  u32 blocked = 0;  // 0 running, 1 import restarted at its bl, 2 native wait resumed as woken
  u32 self_suspend = 0;  // blocked in its own NtSuspendThread: the restart adopts the saved count
  std::string import;  // kImportEntry: the exported import symbol, resolved again at load
  arm_thread_state64_t gp{};
  arm_neon_state64_t neon{};
  u64 band_lo = 0, band_top = 0, record = 0, ctx = 0;
  u64 tls_lo = 0, tls_hi = 0;
  std::vector<u8> ctx_bytes, band;
};

// A wait parked between its wake-up and its return may already have taken the object's signal:
// issuing it again would lose that wake. Only a thread still in the kernel wait, or in a
// yield/sleep where nothing is taken, is safe to restart.
bool StillWaiting(mach_port_t port, const arm_thread_state64_t& gp) {
  const u64 pc = arm_thread_state64_get_pc(gp);
  u32 insn = 0;
  if (pc < 4) {
    return false;
  }
  std::memcpy(&insn, reinterpret_cast<const void*>(pc - 4), 4);
  if (insn != 0xD4001001u) {  // svc #0x80
    return false;
  }
  const std::string leaf = Sym(pc);
  if (leaf == "__semwait_signal" || leaf == "mach_wait_until" || leaf == "swtch_pri") {
    return true;
  }
  if (leaf != "__psynch_cvwait" && leaf != "kevent64" && leaf != "kevent" && leaf != "__select" &&
      leaf != "poll" && leaf != "__ulock_wait" && leaf != "__ulock_wait2") {
    return false;
  }
  thread_basic_info_data_t info{};
  mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
  return thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &n) ==
             KERN_SUCCESS &&
         info.run_state == TH_STATE_WAITING;
}

u64 LandingAddress();

// Runs with every thread parked. Empty string = ok.
std::string AnalyzeThread(X_HANDLE handle, mach_port_t port, const arm_thread_state64_t& gp,
                          const arm_neon_state64_t& neon, void* ctx, const std::vector<NativeImage>& images,
                          ThreadRec& rec) {
  auto in_exe = [&](u64 pc) {
    return std::ranges::any_of(images, [pc](const NativeImage& image) {
      return InRanges(pc, image.code);
    });
  };
  // Recompiled game code is the registered recompiled code section, or a C-linkage function or a
  // patchable-all body (C++ linkage, see IsRecompiledFrameSymbol) in a recompiled image. Other C++
  // in the executable (native hooks) is host code.
  auto game = [&](u64 pc) {
    return in_exe(pc) && (rex::ppc::IsRecompiledCode(pc) || IsRecompiledFrameSymbol(Sym(pc)));
  };
  struct Frame {
    u64 pc, sp, fp;
  };
  std::vector<Frame> f;
  int i0 = -1;
  arm_thread_state64_t at_i0{};
  arm_neon_state64_t neon_i0{};
  // Another thread's registers go in through unw_set_reg. Syscall stubs have no unwind info, so
  // when unwinding from pc stops at once, start at the caller (lr).
  auto walk = [&](u64 start_ip) {
    f.clear();
    i0 = -1;
    unw_context_t uc;
    unw_cursor_t c;
    if (unw_getcontext(&uc) != 0 || unw_init_local(&c, &uc) != 0) {
      return;
    }
    for (int r = 0; r < 29; ++r) {
      unw_set_reg(&c, unw_regnum_t(UNW_ARM64_X0 + r), gp.__x[r]);
    }
    for (int r = 8; r <= 15; ++r) {
      unw_fpreg_t v;
      std::memcpy(&v, &neon.__v[r], 8);
      unw_set_fpreg(&c, unw_regnum_t(UNW_ARM64_D0 + r), v);
    }
    unw_set_reg(&c, UNW_ARM64_FP, arm_thread_state64_get_fp(gp));
    unw_set_reg(&c, UNW_ARM64_LR, arm_thread_state64_get_lr(gp));
    unw_set_reg(&c, UNW_REG_SP, arm_thread_state64_get_sp(gp));
    unw_set_reg(&c, UNW_REG_IP, start_ip);
    do {
      unw_word_t pc = 0, sp = 0, fp = 0;
      unw_get_reg(&c, UNW_REG_IP, &pc);
      unw_get_reg(&c, UNW_REG_SP, &sp);
      unw_get_reg(&c, UNW_ARM64_FP, &fp);
      f.push_back({pc, sp, fp});
      if (i0 < 0 && game(pc) && f.size() > 1) {  // the innermost game frame of a thread in a call
        i0 = int(f.size()) - 1;
        for (int r = 19; r <= 28; ++r) {
          unw_word_t v = 0;
          unw_get_reg(&c, unw_regnum_t(UNW_ARM64_X0 + r), &v);
          at_i0.__x[r] = v;
        }
        for (int r = 8; r <= 15; ++r) {
          unw_fpreg_t v = 0;
          unw_get_fpreg(&c, unw_regnum_t(UNW_ARM64_D0 + r), &v);
          std::memcpy(&neon_i0.__v[r], &v, 8);
        }
      }
    } while (f.size() < 4096 && unw_step(&c) > 0);
  };
  walk(arm_thread_state64_get_pc(gp));
  if (f.size() <= 1 && !game(arm_thread_state64_get_pc(gp))) {
    walk(arm_thread_state64_get_lr(gp));
  }
  if (f.empty()) {
    return "unwind failed";
  }
  if (game(f[0].pc)) {
    i0 = 0;
  }
  if (i0 < 0) {
    return std::format("no game frames (pc in {}, {} frames, oldest {})", Sym(f[0].pc), f.size(),
                       Sym(f.back().pc));
  }
  // Restarting at the guest's bl is exact only when the guest called the VdSwap import directly
  // (VdSwapSafePoint is its first statement); anything between goes through the checks below.
  const bool vd_swap_safe = IsAtVdSwapSafePoint(handle) && i0 > 0 && [&] {
    const std::string callee = Sym(f[i0 - 1].pc - 1);
    const bool import = callee.starts_with("__imp__") || callee.find("GuestToHostThunk") != std::string::npos;
    return import && callee.find("VdSwap") != std::string::npos;  // __imp__VdSwap tail-calls the thunk
  }();
  bool leaf = true;
  for (int i = 0; i < i0; ++i) {
    leaf = leaf && InSystemLib(f[i].pc);
  }
  if (vd_swap_safe) {
    const u64 bl = f[i0].pc - 4;
    if ((*reinterpret_cast<const u32*>(bl) & 0xFC000000u) != 0x94000000u) {
      return "VdSwap safe point caller was not entered by bl";
    }
    rec.blocked = 1;
    rec.gp = at_i0;
    neon_i0.__fpcr = neon.__fpcr;
    neon_i0.__fpsr = neon.__fpsr;
    rec.neon = neon_i0;
    arm_thread_state64_set_fp(rec.gp, f[i0].fp);
    arm_thread_state64_set_sp(rec.gp, f[i0].sp);
    rec.gp.__x[0] = reinterpret_cast<u64>(ctx);
    rec.gp.__x[1] = reinterpret_cast<u64>(Memory().GetVirtualMembase());
    arm_thread_state64_set_pc_fptr(rec.gp, reinterpret_cast<void*>(bl));
    rec.gp.__cpsr = gp.__cpsr;
  } else if (i0 > 0 && !leaf) {
    const std::string callee = Sym(f[i0 - 1].pc - 1);
    // A native hook (C++ in the executable) is called like a guest function, (ctx, base);
    // restarting it is only safe while it waits, so the thread must be inside a system library.
    // shortcut: assumes such hooks only wait and then do their work; a hook with effects before
    // its wait would repeat them.
    const bool native = in_exe(f[i0 - 1].pc) && InSystemLib(f[0].pc);
    // C++ the game's native code calls with C++ arguments (e.g. BO2's job waits).
    const bool cxx_wait = native && callee.rfind("_Z", 0) == 0;
    const bool import = callee.find("GuestToHostThunk") != std::string::npos ||
                        callee.rfind("__imp__", 0) == 0;
    // The poll hook has no arguments or return value, and only reads/waits on host state.
    // Resume at the return PC, dropping the old host wait and preserving the guest ABI.
    const bool guest_poll = callee == "_Z14rex_guest_pollv";
    if (!import && !native && !guest_poll) {
      return "inside engine code " + callee + " (called from " + Sym(f[i0].pc) + ")";
    }
    const u64 bl = f[i0].pc - 4;
    const u32 instruction = *reinterpret_cast<const u32*>(bl);
    if ((instruction & 0xFC000000u) != 0x94000000u) {
      // Reached through a pointer or a guest wrapper that tail-called the import (e.g. one that
      // set up the import's arguments in ctx): calling again would rerun the wrapper. Re-enter the
      // import itself with the caller's frame, as the tail call did; its arguments are in ctx.
      Dl_info entry{};
      if (callee.rfind("__imp__", 0) == 0 &&
          dladdr(reinterpret_cast<void*>(f[i0 - 1].pc - 1), &entry) && entry.dli_sname &&
          entry.dli_saddr && dlsym(RTLD_DEFAULT, entry.dli_sname) == entry.dli_saddr) {
        rec.import = entry.dli_sname;
      } else {
        return std::format("cannot restart {} from {} (instruction {:08X})", callee, Sym(bl),
                           instruction);
      }
    }
    if (!cxx_wait && !guest_poll && !StillWaiting(port, gp)) {
      return "wait in transit at " + Sym(arm_thread_state64_get_pc(gp));
    }
    rec.blocked = rec.import.empty() ? 1 : ThreadRec::kImportEntry;
    rec.gp = at_i0;
    // FPCR/FPSR are thread state, not unwindable callee-saved registers. Preserve them from the
    // parked thread while using the unwound D8-D15 values for the guest frame.
    neon_i0.__fpcr = neon.__fpcr;
    neon_i0.__fpsr = neon.__fpsr;
    rec.neon = neon_i0;
    arm_thread_state64_set_fp(rec.gp, f[i0].fp);
    arm_thread_state64_set_sp(rec.gp, f[i0].sp);
    if (guest_poll) {
      rec.blocked = ThreadRec::kGuestPoll;
      arm_thread_state64_set_pc_fptr(rec.gp, reinterpret_cast<void*>(f[i0].pc));
    } else if (cxx_wait) {
      // Its arguments are gone (caller-saved), so resume just after the call as if the wait
      // returned true: a spurious wake, which a condition wait's callers re-check.
      // shortcut: assumes native waits return bool/int "woken" and tolerate spurious wakes.
      rec.blocked = 2;
      rec.gp.__x[0] = 1;
      arm_thread_state64_set_pc_fptr(rec.gp, reinterpret_cast<void*>(f[i0].pc));
    } else {
      rec.gp.__x[0] = reinterpret_cast<u64>(ctx);
      rec.gp.__x[1] = reinterpret_cast<u64>(Memory().GetVirtualMembase());
      if (rec.import.empty()) {
        arm_thread_state64_set_pc_fptr(rec.gp, reinterpret_cast<void*>(bl));
      } else {
        // pc is set at load from the import's name; lr returns behind the caller's call.
        arm_thread_state64_set_lr_fptr(rec.gp, reinterpret_cast<void*>(f[i0].pc));
        arm_thread_state64_set_pc_fptr(rec.gp, reinterpret_cast<void*>(f[i0].pc));
      }
    }
    rec.gp.__cpsr = gp.__cpsr;
  } else {
    rec.gp = gp;  // running game code (or a system leaf it called): the exact state
    rec.neon = neon;
  }
  size_t i1 = size_t(i0);
  while (i1 + 1 < f.size() && in_exe(f[i1 + 1].pc)) {
    ++i1;
  }
  // A thread a load restored was entered from the park frame: its oldest record returns to the
  // landing, and the game frames end at the park frame's sp (fp - 144, see rex_sp_park).
  const u64* park_record = reinterpret_cast<const u64*>(f[i1].fp);
  const bool restored = park_record && park_record[1] == LandingAddress();
  if (restored) {
    rec.record = f[i1].fp;
    rec.band_top = park_record[0] - 144;
  } else if (i1 + 1 >= f.size() ||
             Sym(f[i1 + 1].pc - 1).find("KernelThread7Execute") == std::string::npos) {
    return "game frames not entered from KernelThread::Execute (" +
           Sym(f[std::min(i1 + 1, f.size() - 1)].pc - 1) + ")";
  }
  for (size_t i = size_t(i0); i <= i1; ++i) {
    if (std::ranges::any_of(images, [&](const NativeImage& image) {
          return image.child_has_tls && InRanges(f[i].pc, image.code);
        })) {
      return "cannot save a call chain in a child image with native TLS (" + Sym(f[i].pc) + ")";
    }
    if (!game(f[i].pc)) {
      return "host code between game frames (" + Sym(f[i].pc) + ")";
    }
  }
  if (!restored) {
    rec.record = f[i1].fp;
    if (rec.record < (arm_thread_state64_get_sp(rec.gp) & ~15ull) ||
        rec.record + 16 > f[i1 + 1].sp) {
      return "oldest frame record outside the game frames";
    }
    if (reinterpret_cast<const u64*>(rec.record)[1] != f[i1 + 1].pc) {
      return "oldest frame record not found";
    }
    rec.band_top = f[i1 + 1].sp;
  } else if (rec.record < (arm_thread_state64_get_sp(rec.gp) & ~15ull) ||
             rec.record + 16 > rec.band_top) {
    return "oldest frame record outside the game frames";
  }
  rec.band_lo = (arm_thread_state64_get_sp(rec.gp) - 256) & ~15ull;  // + red zone
  if (pthread_t pt = pthread_from_mach_thread_np(port)) {
    const u64 hi = reinterpret_cast<u64>(pthread_get_stackaddr_np(pt));
    const u64 lo = hi - pthread_get_stacksize_np(pt);
    if (rec.band_lo < lo || rec.band_top > hi || rec.band_lo >= rec.band_top) {
      return std::format("game frames {:X}-{:X} outside the thread's stack {:X}-{:X} (sp {:X})",
                         rec.band_lo, rec.band_top, lo, hi, arm_thread_state64_get_sp(rec.gp));
    }
  } else {
    return "no pthread for the thread";
  }
  rec.band.assign(reinterpret_cast<const u8*>(rec.band_lo),
                  reinterpret_cast<const u8*>(rec.band_top));
  rec.ctx = reinterpret_cast<u64>(ctx);
  rec.ctx_bytes.assign(static_cast<const u8*>(ctx),
                       static_cast<const u8*>(ctx) + sizeof(PPCContext));
  return {};
}

void PutRec(Writer& out, const ThreadRec& rec) {
  out.Put(rec.handle);
  out.Put(rec.thread_id);
  out.Put(rec.blocked);
  if (rec.blocked == ThreadRec::kUnstarted) return;
  out.Put(rec.self_suspend);
  if (rec.blocked == ThreadRec::kImportEntry) out.Str(rec.import);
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
  rec.blocked = in.Get<u32>();
  if (rec.blocked == ThreadRec::kUnstarted) return rec;
  rec.self_suspend = in.Get<u32>();
  if (rec.blocked == ThreadRec::kImportEntry) {
    rec.import = in.Str();
    if (!rec.import.starts_with("__imp__")) in.ok = false;
  }
  if (rec.blocked > ThreadRec::kGuestPoll) in.ok = false;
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

// --- Object hooks --------------------------------------------------------------------------------
enum : u8 { kHostThread = 0, kGuestThread = 1, kExitedThread = 2 };

struct PendingModule {
  ModuleObject* module = nullptr;
  u32 hmodule_ptr = 0;
  u32 guest_xex_header = 0;
  std::vector<X_HANDLE> dependencies;
};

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

struct PendingThread {
  KernelThread::SaveRecord record;
};

ObjectTable::StateHooks FileLoadHooks(std::vector<PendingThread>& threads,
                                     const std::vector<ObjectPin>& live_objects,
                                     std::vector<PendingModule>& modules) {
  ObjectTable::StateHooks hooks;
  hooks.restore = [&threads](ObjectType type, Reader& in) -> std::unique_ptr<KernelObject> {
    switch (type) {
      case ObjectType::kThread: {
        const u8 kind = in.Get<u8>();
        if (kind == kHostThread) {
          return nullptr;
        }
        if (kind == kExitedThread) {
          return MakeObject<ThreadRef>(0u, &Registry());
        }
        PendingThread pending{GetSaveRecord(in)};
        auto object = MakeObject<ThreadRef>(pending.record.thread_id, &Registry());
        threads.push_back(std::move(pending));
        return object;
      }
      case ObjectType::kFile: {
        const std::filesystem::path file_path = GetRootedPath(in, State().GetUserDataRoot());
        const std::string path = rex::string::PathToUTF8(file_path);
        const auto access = static_cast<filesystem::Access>(in.Get<u32>());
        const u64 position = in.Get<u64>();
        const bool synchronous = in.Get<u8>();
        if (!in.ok) {
          return nullptr;
        }
        filesystem::OpenOptions options;
        options.access = access;
        auto opened = State().GetFileSystem()->Open(path, options);
        if (!opened) {
          REXSYS_ERROR("[savepoint] load: {} did not open again, {}", path,
                       opened.error().message);
          in.ok = false;
          return nullptr;
        }
        auto object = MakeObject<FileObject>(std::move(opened->file), synchronous);
        auto& file = std::get<FileObject>(object->data);
        file.owner = TitleState::GetActive();
        file.SetPosition(position);
        return object;
      }
      case ObjectType::kXAM: {
        const u32 tag = in.Get<u32>();
        const std::string state = in.Str();
        const XAMRestoreFunction restore = in.ok ? FindXAMRestore(tag) : nullptr;
        std::unique_ptr<IXAMObject> body =
            restore ? restore(std::vector<u8>(state.begin(), state.end())) : nullptr;
        if (!body) {
          REXSYS_ERROR("[savepoint] load: XAM object with tag {:08X} did not restore", tag);
          in.ok = false;
          return nullptr;
        }
        return MakeObject<XAMObject>(std::move(body));
      }
      default:
        return nullptr;
    }
  };
  hooks.keep = [&live_objects, &modules](ObjectType type, Reader& in) -> KernelObject* {
    if (type != ObjectType::kModule) {
      return nullptr;
    }
    const auto module_type = static_cast<ModuleType>(in.Get<u8>());
    const std::string path = in.Str();
    PendingModule pending;
    pending.hmodule_ptr = in.Get<u32>();
    pending.guest_xex_header = in.Get<u32>();
    const u32 count = in.Get<u32>();
    if (!in.ok || path.empty() || !pending.hmodule_ptr || count > 4096) {
      in.ok = false;
      return nullptr;
    }
    pending.dependencies.resize(count);
    for (X_HANDLE& handle : pending.dependencies) {
      handle = in.Get<X_HANDLE>();
    }
    if (!in.ok || !in.AtEnd()) {
      in.ok = false;
      return nullptr;
    }
    for (const ObjectPin& pin : live_objects) {
      KernelObject& object = pin.GetKernelObject();
      auto* module = std::get_if<ModuleObject>(&object.data);
      if (module && module->type == module_type &&
          rex::string::utf8_equal_case(module->path, path)) {
        pending.module = module;
        modules.push_back(std::move(pending));
        return &object;
      }
    }
    REXSYS_ERROR("[savepoint] load: module {} has no live counterpart", path);
    in.ok = false;
    return nullptr;
  };
  hooks.drop_missing = [](ObjectType type) { return type == ObjectType::kThread; };
  return hooks;
}

// --- Park frame ----------------------------------------------------------------------------------
// A restored thread parks in rex_sp_park, an assembly frame saving every callee-saved register with
// unwind info. The loader copies the saved band below it and points the oldest game frame's record
// at the park frame with the landing as return address: a thread whose entry returns lands in the
// park frame and returns the guest r3 as its exit code; a ThreadStop thrown in game code unwinds
// through the park frame to the thread body as if Execute had been called.
struct Parked {
  u64 fp = 0;                 // offset 0: the park frame (written by rex_sp_park)
  std::atomic<u32> ready{0};  // offset 8: set once parked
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

}  // namespace
}  // namespace rex::kernel::savepoint

namespace rex::kernel::savepoint {

namespace {
constexpr std::array<std::string_view, 3> kWritableCachePartitions = {
    "files", "cache0", "cache1"};

bool ValidCacheRelativePath(const std::filesystem::path& path) {
  if (path.empty() || path.is_absolute()) return false;
  auto component = path.begin();
  if (component == path.end() || *component++ != "cache" || component == path.end()) return false;
  const std::string partition = component++->string();
  if (std::ranges::find(kWritableCachePartitions, partition) == kWritableCachePartitions.end()) {
    return false;
  }
  if (component == path.end()) return false;
  for (; component != path.end(); ++component) {
    if (*component == ".." || *component == ".") return false;
  }
  return true;
}

bool EnsureCacheDirectories(const std::filesystem::path& root,
                            const std::filesystem::path& directory) {
  const auto relative = directory.lexically_relative(root);
  if (relative.empty() || relative.is_absolute()) return false;
  auto current = root;
  for (const auto& component : relative) {
    if (component == "." || component == "..") return false;
    current /= component;
    std::error_code ec;
    auto status = std::filesystem::symlink_status(current, ec);
    if (ec == std::errc::no_such_file_or_directory ||
        (!ec && status.type() == std::filesystem::file_type::not_found)) {
      ec.clear();
      if (!std::filesystem::create_directory(current, ec) && ec) return false;
      status = std::filesystem::symlink_status(current, ec);
    }
    if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
      return false;
    }
  }
  return true;
}

bool WriteCacheFileAtomically(const std::filesystem::path& destination,
                              const std::vector<u8>& data) {
  std::string staging = destination.string() + ".savepoint-XXXXXX";
  const int fd = ::mkstemp(staging.data());
  if (fd < 0) return false;
  bool ok = ::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
  size_t written = 0;
  while (ok && written < data.size()) {
    const ssize_t count = ::write(fd, data.data() + written, data.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) {
      ok = false;
      break;
    }
    written += static_cast<size_t>(count);
  }
  if (ok && ::fsync(fd) != 0) ok = false;
  if (::close(fd) != 0) ok = false;
  if (ok && ::rename(staging.c_str(), destination.c_str()) == 0) return true;
  ::unlink(staging.c_str());
  return false;
}

std::filesystem::path CreateTempSiblingDir(const std::filesystem::path& parent,
                                           std::string_view prefix) {
  std::string tmpl = (parent / std::format("{}-XXXXXX", prefix)).string();
  if (!::mkdtemp(tmpl.data())) return {};
  return std::filesystem::path(tmpl);
}
}  // namespace

static_assert(kWritableCachePartitions.size() == 3);

bool RecoverInterruptedCacheRestore(const std::filesystem::path& user_root) {
  if (user_root.empty()) return true;
  const auto root = std::filesystem::absolute(user_root).lexically_normal();
  std::error_code ec;
  const auto root_status = std::filesystem::symlink_status(root, ec);
  if (ec == std::errc::no_such_file_or_directory ||
      (!ec && root_status.type() == std::filesystem::file_type::not_found)) {
    return true;
  }
  if (ec || std::filesystem::is_symlink(root_status) ||
      !std::filesystem::is_directory(root_status)) {
    return false;
  }

  const auto cache_root = root / "cache";
  ec.clear();
  const auto cache_status = std::filesystem::symlink_status(cache_root, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) return false;
  if (!ec && std::filesystem::is_symlink(cache_status)) {
    REXSYS_ERROR("[savepoint] cache recovery refused: cache root '{}' is a symlink",
                 cache_root.string());
    return false;
  }

  struct BackupCandidate {
    std::filesystem::path path;
    std::filesystem::file_time_type mtime{};
  };
  std::vector<BackupCandidate> backups;
  ec.clear();
  for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code entry_ec;
    const auto status = it->symlink_status(entry_ec);
    if (entry_ec || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
      continue;
    }
    const std::string name = it->path().filename().string();
    if (!name.starts_with(".cache-backup-")) continue;
    auto mtime = it->last_write_time(entry_ec);
    backups.push_back({it->path(), entry_ec ? std::filesystem::file_time_type{} : mtime});
  }
  if (ec) return false;
  if (backups.empty()) return true;

  // Recover newest backup first if more than one leftover backup directory exists.
  std::ranges::sort(backups, [](const BackupCandidate& a, const BackupCandidate& b) {
    return a.mtime > b.mtime;
  });

  bool all_ok = true;
  for (const auto& backup : backups) {
    bool backup_ok = true;
    for (const std::string_view partition : kWritableCachePartitions) {
      const auto backup_part = backup.path / partition;
      ec.clear();
      const auto backup_part_status = std::filesystem::symlink_status(backup_part, ec);
      if (ec == std::errc::no_such_file_or_directory ||
          (!ec && backup_part_status.type() == std::filesystem::file_type::not_found)) {
        continue;
      }
      if (ec || std::filesystem::is_symlink(backup_part_status)) {
        backup_ok = false;
        all_ok = false;
        continue;
      }

      const auto live_part = cache_root / partition;
      ec.clear();
      const auto live_status = std::filesystem::symlink_status(live_part, ec);
      if (ec && ec != std::errc::no_such_file_or_directory) {
        REXSYS_ERROR(
            "[savepoint] cache recovery: cannot inspect live partition '{}' ({}); "
            "preserving backup '{}'",
            live_part.string(), ec.message(), backup.path.string());
        backup_ok = false;
        all_ok = false;
        continue;
      }
      const bool live_missing =
          ec == std::errc::no_such_file_or_directory ||
          live_status.type() == std::filesystem::file_type::not_found;
      if (!live_missing) {
        continue;
      }
      if (!EnsureCacheDirectories(root, cache_root)) {
        REXSYS_ERROR(
            "[savepoint] cache recovery: cannot create cache root '{}'; preserving backup '{}'",
            cache_root.string(), backup.path.string());
        backup_ok = false;
        all_ok = false;
        continue;
      }
      ec.clear();
      std::filesystem::rename(backup_part, live_part, ec);
      if (ec) {
        REXSYS_ERROR(
            "[savepoint] cache recovery: failed to restore '{}' -> '{}' ({}); "
            "preserving backup '{}'",
            backup_part.string(), live_part.string(), ec.message(), backup.path.string());
        backup_ok = false;
        all_ok = false;
      } else {
        REXSYS_WARN("[savepoint] cache recovery: restored missing partition '{}' from '{}'",
                    live_part.string(), backup.path.string());
      }
    }
    if (backup_ok) {
      ec.clear();
      std::filesystem::remove_all(backup.path, ec);
    }
  }
  return all_ok;
}

CacheRestoreTransaction::~CacheRestoreTransaction() {
  if (active_ && !committed_) {
    Rollback();
  } else {
    CleanupTempDirs(/*preserve_backup=*/false);
  }
}

bool CacheRestoreTransaction::StageAndActivate(const std::filesystem::path& user_root,
                                               bool has_cache_root,
                                               const std::vector<CacheFile>& files) {
  if (!has_cache_root) return files.empty();
  if (user_root.empty()) return false;
  for (const CacheFile& file : files) {
    if (!ValidCacheRelativePath(file.relative_path) ||
        file.data.size() > std::numeric_limits<u32>::max()) {
      return false;
    }
  }
  root_ = std::filesystem::absolute(user_root).lexically_normal();
  cache_root_ = root_ / "cache";

  std::error_code ec;
  const auto cache_status = std::filesystem::symlink_status(cache_root_, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) return false;
  if (!ec && std::filesystem::is_symlink(cache_status)) {
    // Never remove a symlink at the cache root.
    return false;
  }
  const bool cache_root_missing =
      ec == std::errc::no_such_file_or_directory ||
      cache_status.type() == std::filesystem::file_type::not_found;
  if (!cache_root_missing && !std::filesystem::is_directory(cache_status)) {
    return false;
  }

  ec.clear();
  std::filesystem::create_directories(root_, ec);
  if (ec) return false;

  staging_dir_ = CreateTempSiblingDir(root_, ".cache-stage");
  backup_dir_ = CreateTempSiblingDir(root_, ".cache-backup");
  if (staging_dir_.empty() || backup_dir_.empty()) {
    CleanupTempDirs(/*preserve_backup=*/false);
    return false;
  }

  for (const std::string_view partition : kWritableCachePartitions) {
    if (!EnsureCacheDirectories(staging_dir_, staging_dir_ / "cache" / partition)) {
      CleanupTempDirs(/*preserve_backup=*/false);
      return false;
    }
  }
  for (const CacheFile& file : files) {
    const auto destination = staging_dir_ / file.relative_path;
    if (!EnsureCacheDirectories(staging_dir_, destination.parent_path()) ||
        !WriteCacheFileAtomically(destination, file.data)) {
      CleanupTempDirs(/*preserve_backup=*/false);
      return false;
    }
  }

  if (cache_root_missing) {
    if (!EnsureCacheDirectories(root_, cache_root_)) {
      CleanupTempDirs(/*preserve_backup=*/false);
      return false;
    }
    created_cache_root_ = true;
  }

  active_ = true;
  for (size_t i = 0; i < kWritableCachePartitions.size(); ++i) {
    const auto live_part = cache_root_ / kWritableCachePartitions[i];
    const auto backup_part = backup_dir_ / kWritableCachePartitions[i];
    const auto staged_part = staging_dir_ / "cache" / kWritableCachePartitions[i];

    ec.clear();
    const auto part_status = std::filesystem::symlink_status(live_part, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
      Rollback();
      return false;
    }
    const bool live_exists =
        !ec && part_status.type() != std::filesystem::file_type::not_found;
    if (live_exists) {
      ec.clear();
      std::filesystem::rename(live_part, backup_part, ec);
      if (ec) {
        Rollback();
        return false;
      }
      moved_to_backup_[i] = true;
    }

    ec.clear();
    std::filesystem::rename(staged_part, live_part, ec);
    if (ec) {
      Rollback();
      return false;
    }
    installed_staged_[i] = true;
  }

  ec.clear();
  std::filesystem::remove_all(staging_dir_, ec);
  staging_dir_.clear();
  return true;
}

void CacheRestoreTransaction::Commit() {
  if (!active_ || committed_) return;
  CleanupTempDirs(/*preserve_backup=*/false);
  committed_ = true;
}

bool CacheRestoreTransaction::Rollback() {
  if (!active_ || committed_) {
    CleanupTempDirs(/*preserve_backup=*/false);
    return true;
  }
  bool all_restored = true;
  for (size_t i = 0; i < kWritableCachePartitions.size(); ++i) {
    const auto live_part = cache_root_ / kWritableCachePartitions[i];
    const auto backup_part = backup_dir_ / kWritableCachePartitions[i];
    std::error_code ec;
    if (installed_staged_[i]) {
      std::filesystem::remove_all(live_part, ec);
      if (ec) {
        all_restored = false;
        REXSYS_ERROR(
            "[savepoint] cache rollback: failed to remove staged partition '{}' ({}); "
            "preserving original cache backup at '{}'",
            live_part.string(), ec.message(), backup_dir_.string());
        continue;
      }
      installed_staged_[i] = false;
    }
    if (moved_to_backup_[i]) {
      ec.clear();
      std::filesystem::rename(backup_part, live_part, ec);
      if (ec) {
        all_restored = false;
        REXSYS_ERROR(
            "[savepoint] cache rollback: failed to restore '{}' -> '{}' ({}); "
            "preserving original cache backup at '{}'",
            backup_part.string(), live_part.string(), ec.message(), backup_dir_.string());
      } else {
        moved_to_backup_[i] = false;
      }
    }
  }
  CleanupTempDirs(/*preserve_backup=*/!all_restored);
  if (all_restored && created_cache_root_) {
    std::error_code ec;
    std::filesystem::remove(cache_root_, ec);
    created_cache_root_ = false;
  }
  active_ = false;
  return all_restored;
}

void CacheRestoreTransaction::CleanupTempDirs(bool preserve_backup) {
  std::error_code ec;
  if (!staging_dir_.empty()) {
    std::filesystem::remove_all(staging_dir_, ec);
    staging_dir_.clear();
  }
  if (!backup_dir_.empty()) {
    if (preserve_backup) {
      REXSYS_ERROR(
          "[savepoint] cache rollback incomplete; leaving backup directory intact at '{}'",
          backup_dir_.string());
    } else {
      ec.clear();
      std::filesystem::remove_all(backup_dir_, ec);
    }
    backup_dir_.clear();
  }
}

std::string CaptureCacheFiles(const std::filesystem::path& user_root,
                              std::vector<CacheFile>& files) {
  files.clear();
  if (user_root.empty()) return {};
  const auto root = std::filesystem::absolute(user_root).lexically_normal();
  std::error_code cache_status_error;
  if (std::filesystem::is_symlink(std::filesystem::symlink_status(
          root / "cache", cache_status_error))) {
    return "writable cache root is a symlink: " + (root / "cache").string();
  }
  if (cache_status_error && cache_status_error != std::errc::no_such_file_or_directory) {
    return "cannot inspect writable cache root " + (root / "cache").string();
  }
  for (const std::string_view partition : kWritableCachePartitions) {
    const auto directory = root / "cache" / partition;
    std::error_code ec;
    if (!std::filesystem::exists(directory, ec)) {
      if (ec) return "cannot inspect writable cache partition " + directory.string();
      continue;
    }
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(directory, ec))) {
      continue;
    }
    std::filesystem::recursive_directory_iterator it(
        directory, std::filesystem::directory_options::none, ec), end;
    if (ec) return "cannot enumerate writable cache partition " + directory.string();
    for (; it != end; it.increment(ec)) {
      if (ec) return "cannot enumerate writable cache partition " + directory.string();
      const auto status = it->symlink_status(ec);
      if (ec) return "cannot inspect writable cache file " + it->path().string();
      if (std::filesystem::is_symlink(status)) {
        if (std::filesystem::is_directory(status)) it.disable_recursion_pending();
        continue;
      }
      if (!std::filesystem::is_regular_file(status)) continue;
      const u64 size = it->file_size(ec);
      if (ec || size > std::numeric_limits<u32>::max()) {
        return "writable cache file is too large or unreadable: " + it->path().string();
      }
      CacheFile file;
      file.relative_path = it->path().lexically_relative(root);
      if (!ValidCacheRelativePath(file.relative_path)) {
        return "invalid writable cache path " + it->path().string();
      }
      file.data.resize(size_t(size));
      std::ifstream input(it->path(), std::ios::binary);
      if (!input || (size && !input.read(reinterpret_cast<char*>(file.data.data()), size))) {
        return "cannot read writable cache file " + it->path().string();
      }
      files.push_back(std::move(file));
    }
  }
  std::ranges::sort(files, {}, &CacheFile::relative_path);
  return {};
}

bool RestoreCacheFiles(const std::filesystem::path& user_root, bool has_cache_root,
                       const std::vector<CacheFile>& files) {
  CacheRestoreTransaction transaction;
  if (!transaction.StageAndActivate(user_root, has_cache_root, files)) return false;
  transaction.Commit();
  return true;
}

}  // namespace rex::kernel::savepoint

// Returns the exit code (low 32 bits), or with nullptr the landing address.
extern "C" u64 rex_sp_park(rex::kernel::savepoint::Parked* parked);
extern "C" int rex_sp_exit_code() {
  return int(rex::kernel::KernelThread::GetCallingThread()->GetThreadState()->GetContext()->r3.u32);
}
// x0 == 0 returns the landing's address. The frame matches the compiler's own layout so its unwind
// info is the compact frame encoding: CFA = fp + 16, registers stored below fp.
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl _rex_sp_park\n"
    "_rex_sp_park:\n"
    ".cfi_startproc\n"
    "  cbnz x0, 2f\n"
    "  adr x0, Lrex_sp_landing\n"
    "  ret\n"
    "2:\n"
    "  stp d15, d14, [sp, #-160]!\n"
    "  stp d13, d12, [sp, #16]\n"
    "  stp d11, d10, [sp, #32]\n"
    "  stp d9, d8, [sp, #48]\n"
    "  stp x28, x27, [sp, #64]\n"
    "  stp x26, x25, [sp, #80]\n"
    "  stp x24, x23, [sp, #96]\n"
    "  stp x22, x21, [sp, #112]\n"
    "  stp x20, x19, [sp, #128]\n"
    "  stp x29, x30, [sp, #144]\n"
    "  add x29, sp, #144\n"
    ".cfi_def_cfa w29, 16\n"
    ".cfi_offset w30, -8\n"
    ".cfi_offset w29, -16\n"
    ".cfi_offset w19, -24\n"
    ".cfi_offset w20, -32\n"
    ".cfi_offset w21, -40\n"
    ".cfi_offset w22, -48\n"
    ".cfi_offset w23, -56\n"
    ".cfi_offset w24, -64\n"
    ".cfi_offset w25, -72\n"
    ".cfi_offset w26, -80\n"
    ".cfi_offset w27, -88\n"
    ".cfi_offset w28, -96\n"
    ".cfi_offset b8, -104\n"
    ".cfi_offset b9, -112\n"
    ".cfi_offset b10, -120\n"
    ".cfi_offset b11, -128\n"
    ".cfi_offset b12, -136\n"
    ".cfi_offset b13, -144\n"
    ".cfi_offset b14, -152\n"
    ".cfi_offset b15, -160\n"
    "  str x29, [x0]\n"
    "  mov w9, #1\n"
    "  add x10, x0, #8\n"
    "  stlr w9, [x10]\n"
    "  add x10, x0, #12\n"
    "1:\n"
    "  yield\n"  // user mode, no syscall: the loader replaces this state
    "  ldar w9, [x10]\n"
    "  cbz w9, 1b\n"
    "  mov w0, #0\n"
    "  b 3f\n"
    "  nop\n"  // an unwinder looks up return address - 1: keep it inside this frame
    "Lrex_sp_landing:\n"
    "  sub sp, x29, #144\n"
    "  bl _rex_sp_exit_code\n"
    "3:\n"
    "  ldp x29, x30, [sp, #144]\n"
    "  ldp x20, x19, [sp, #128]\n"
    "  ldp x22, x21, [sp, #112]\n"
    "  ldp x24, x23, [sp, #96]\n"
    "  ldp x26, x25, [sp, #80]\n"
    "  ldp x28, x27, [sp, #64]\n"
    "  ldp d9, d8, [sp, #48]\n"
    "  ldp d11, d10, [sp, #32]\n"
    "  ldp d13, d12, [sp, #16]\n"
    "  ldp d15, d14, [sp], #160\n"
    "  ret\n"
    ".cfi_endproc\n");

namespace rex::kernel::savepoint {
namespace {

u64 LandingAddress() {
  return rex_sp_park(nullptr);
}

// Moves every 8-byte word that points into an old range by that range's delta.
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

std::vector<BaseHeap*> AllHeaps() {
  std::vector<BaseHeap*> heaps;
  for (u32 base : {0x00000000u, 0x40000000u, 0x80000000u, 0x90000000u, 0xA0000000u, 0xC0000000u,
                   0xE0000000u}) {
    if (BaseHeap* heap = Memory().LookupHeap(base)) {
      heaps.push_back(heap);
    }
  }
  heaps.push_back(Memory().GetPhysicalHeap());
  return heaps;
}

// Host page access follows the page tables a load put back.
void SyncHeapAccess(BaseHeap* heap) {
  u64 addr = heap->GetHeapBase();
  const u64 end = u64(heap->GetHeapBase()) + heap->GetHeapSize();
  while (addr < end) {
    HeapAllocation info{};
    if (!heap->QueryRegionInfo(u32(addr), &info)) {
      break;
    }
    const u32 size = info.region_size ? info.region_size : heap->GetPageSize();
    if ((info.state & kMemoryAllocationCommit) && info.region_size) {
      heap->Protect(u32(addr), size, info.protect);
    }
    addr += size;
  }
}

}  // namespace

void NoteGuestThreadStart(u32 thread_id) {
  const auto block = ExeTlsBlock();
  std::lock_guard lock(g_tls_mutex);
  g_tls[thread_id] = block;
}

std::string WriteFile(const std::string& path, u32 frame) {
  struct VdSwapCaptureGuard {
    VdSwapCaptureGuard() { HoldVdSwapSafePoint(); }
    ~VdSwapCaptureGuard() { ReleaseVdSwapSafePoint(); }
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
  auto analyze = [&]() -> std::string {
    recs.clear();
    kernel = {};
    bool nudged = false;
    if (Registry().HasGuestFibers()) {
      return "the title made fibers of its own (not saved yet)";
    }
    constexpr const char* kAbandoned = "busy (the analysis ran out of time; try again)";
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
        rec.blocked = ThreadRec::kUnstarted;
        recs.push_back(std::move(rec));
        continue;
      }
      if (!thread.IsRunning() || !thread.GetThread() || !thread.GetThreadState()) {
        return std::format("guest thread {:08X} has not started", thread.GetHandle());
      }
      const mach_port_t port = mach_port_t(thread.GetThread()->GetSystemID());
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
      std::string error = AnalyzeThread(thread.GetHandle(), port, gp, neon,
                                        thread.GetThreadState()->GetContext(), images, rec);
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
      const bool settled = rec.blocked == 1 || rec.blocked == ThreadRec::kImportEntry ||
                           rec.blocked == ThreadRec::kGuestPoll ||
                           (rec.blocked == 2 && StillWaiting(port, gp));
      if (error.empty() && !settled && tries < 75 &&
          Clock::now() - retry_start < std::chrono::seconds(15)) {
        error = rec.blocked ? "woken in a native wait" : "running in game code";
      }
      if (error.empty() && thread.IsSelfSuspendWaiting()) {
        rec.self_suspend = 1;
        if (rec.blocked != 1 && rec.blocked != ThreadRec::kImportEntry) {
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
                    rec.blocked ? "woken in a native wait" : "running in game code", tries);
      }
      rec.handle = thread.GetHandle();
      rec.thread_id = thread.GetThreadID();
      {
        std::lock_guard lock(g_tls_mutex);
        if (auto it = g_tls.find(rec.thread_id); it != g_tls.end()) {
          rec.tls_lo = it->second.first;
          rec.tls_hi = it->second.second;
        }
      }
      recs.push_back(std::move(rec));
    }
    if (AnalysisAbandoned()) return kAbandoned;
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
  bool tried_late = false;
  for (tries = 1; Clock::now() - retry_start < std::chrono::seconds(20) || !tried_late; ++tries) {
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
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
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
    threads.Put(kGuestVariables);
    threads.Put(u32(guest_variables.size()));
    for (const auto& value : guest_variables) {
      threads.Str(value.name);
      threads.Put(value.address);
      threads.Str({reinterpret_cast<const char*>(value.game_value.data()), value.game_value.size()});
      threads.Str({reinterpret_cast<const char*>(value.applied.data()), value.applied.size()});
    }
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

namespace {

std::mutex g_parked_mutex;
std::vector<std::unique_ptr<Parked>> g_parked;

Parked* FindParked(u32 thread_id) {
  std::lock_guard lock(g_parked_mutex);
  for (auto& parked : g_parked) {
    if (parked->thread_id == thread_id) {
      return parked.get();
    }
  }
  return nullptr;
}

int ParkRestored(KernelThread& self) {
  Parked* pk = FindParked(self.GetThreadID());
  if (!pk) {
    return 0;
  }
  // Mutants this thread owned at the save: the platform mutant must belong to this host thread.
  for (auto& owned : pk->mutants) {
    auto& mutant = std::get<MutantObject>(owned.pin.GetData());
    MutantObject fresh(true, mutant.guest_mutant);
    for (i32 i = 1; i < owned.holds; ++i) {
      rex::platform::Wait(fresh.mutant.get(), false, std::chrono::milliseconds(0));
    }
    fresh.owner_thread_id = owned.owner;
    fresh.hold_count = owned.holds;
    fresh.abandoned = owned.abandoned;
    mutant.Adopt(fresh);
  }
  pk->mutants.clear();
  pk->port = mach_thread_self();
  pk->tls = ExeTlsBlock();
  {
    std::lock_guard lock(g_tls_mutex);
    g_tls[self.GetThreadID()] = pk->tls;
  }
  return int(rex_sp_park(pk));
}

bool LoadError(const std::string& message) {
  REXSYS_ERROR("[savepoint] load: {}", message);
  return false;
}

}  // namespace

namespace {

struct MappedSavepoint {
  explicit MappedSavepoint(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
      error = "no file";
      return;
    }
    struct stat stat{};
    if (::fstat(fd, &stat) == 0 && stat.st_size > 0) {
      size = static_cast<size_t>(stat.st_size);
      address = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    }
    ::close(fd);
    if (address == MAP_FAILED) error = "not a save point file";
  }

  ~MappedSavepoint() {
    if (address != MAP_FAILED) ::munmap(address, size);
  }

  Reader Read() const { return Reader{{static_cast<const u8*>(address), size}}; }

  void* address = MAP_FAILED;
  size_t size = 0;
  std::string error;
};

struct SnapshotPrefix {
  Head head{};
  SavedModules modules;
  std::vector<rex::xam::OpenPackageRecord> packages;
  std::vector<std::pair<std::string, u64>> images;

  std::string Read(Reader& in) {
    const u8* magic = in.Take(8);
    if (!magic || std::memcmp(magic, kMagic, 8) != 0) {
      return "not a save point file";
    }
    if (const u32 version = in.Get<u32>(); version != kVersion) {
      return std::format("saved in another format (version {}, this build reads {})", version,
                         kVersion);
    }
    const u8* uuid = in.Take(16);
    u8 mine[16];
    if (!uuid || !BuildUuid(mine) || std::memcmp(uuid, mine, 16) != 0) {
      return "saved by another build of the game (a save state loads only in the build that made it)";
    }
    head = in.Get<Head>();
    if (!modules.Read(in)) return "the file is damaged (module registry)";
    const u32 count = in.Get<u32>();
    if (!in.ok || count > 256) return "the file is damaged (content packages)";
    packages.resize(count);
    std::unordered_set<u32> devices;
    std::unordered_set<rex::string::StringKeyIgnoreCase> roots;
    for (auto& package : packages) {
      package.root_name = in.Str();
      package.device_index = in.Get<u32>();
      const auto source = GetRootedPath(in, State().GetUserDataRoot());
      package.package_path = rex::string::PathToUTF8(source);
      package.data = in.Get<rex::kernel::XCONTENT_AGGREGATE_DATA>();
      package.license = in.Get<u32>();
      if (!in.ok || package.root_name.empty() || package.device_index == 0 ||
          package.device_index > std::numeric_limits<int>::max() ||
          !devices.insert(package.device_index).second ||
          !roots.insert(rex::string::StringKeyIgnoreCase::Create(package.root_name)).second) {
        return "the file is damaged (content packages)";
      }
      std::error_code ec;
      const auto type = std::filesystem::status(source, ec).type();
      if (ec || (type != std::filesystem::file_type::directory &&
                 type != std::filesystem::file_type::regular)) {
        return std::format("saved content package is unavailable: {}", package.package_path);
      }
    }
    const u32 image_count = in.Get<u32>();
    if (!in.ok || image_count == 0 || image_count > 4096) {
      return "the file is damaged (native images)";
    }
    images.resize(image_count);
    std::unordered_set<std::string> image_names;
    for (auto& [name, base] : images) {
      name = in.Str();
      base = in.Get<u64>();
      if (!in.ok || name.empty() || !base || !image_names.insert(name).second) {
        return "the file is damaged (native images)";
      }
    }
    return {};
  }

  std::string CheckModules(const std::function<std::string(std::unordered_set<std::string>&)>&
                               check_body = {}) const {
    std::unordered_set<std::string> available_images;
    if (const char* main_image = _dyld_get_image_name(0)) {
      available_images.insert(std::filesystem::path(main_image).filename().string());
    }
    const bool has_title = TitleState::GetActive() != nullptr;
    if (!has_title) {
      if (!modules.user_paths.empty() || !packages.empty()) {
        return "there is no active title to check the saved dependencies";
      }
    } else {
      auto& module_registry = static_cast<ModuleRegistry&>(State().GetModuleRegistry());
      for (const NativeImage& image : GetNativeImages(module_registry)) {
        available_images.insert(image.name);
      }

      auto& live_fs = *State().GetFileSystem();
      auto package_fs = packages.empty() ? nullptr : GetKernelServices()->file_system->Create();
      std::vector<std::string> package_devices;
      for (const auto& package : packages) {
        auto device = std::format("\\Device\\Content\\{}\\", package.device_index);
        auto source = rex::string::to_path(package.package_path);
        std::error_code ec;
        const auto type = std::filesystem::is_directory(source, ec)
                              ? filesystem::ProviderType::kHostDirectory
                              : filesystem::ProviderType::kSTFS;
        const filesystem::MountEntry mount{
            .path = device,
            .type = type,
            .source = source,
            .null_paths = {},
        };
        if (!package_fs->Mount(mount) || !package_fs->Link(package.root_name + ":", device)) {
          return "saved content package cannot be mounted: " + package.package_path;
        }
        package_devices.push_back(std::move(device));
      }

      for (const auto& path : modules.user_paths) {
        // Recorded paths are canonical device paths. Resolve packaged XEX files against the
        // saved mounts: the live title can be using another package under the same device id.
        const auto belongs_to_package = [&](const std::string& device) {
          return rex::string::utf8_starts_with_case(path, device);
        };
        const bool saved_package = package_fs &&
            (package_fs->FindLink(path) || std::ranges::any_of(package_devices, belongs_to_package));
        auto& fs = saved_package ? *package_fs : live_fs;
        if (!fs.Open(path, {.require_file = true})) {
          return "saved module is unavailable: " + path;
        }
        std::string expected_image;
        if (std::string error =
                module_registry.CheckUserModuleRecompiledLibrary(path, &fs, &expected_image);
            !error.empty()) {
          return error;
        }
        if (!expected_image.empty()) {
          available_images.insert(std::move(expected_image));
        }
      }
    }

    for (const auto& [name, saved_base] : images) {
      if (!available_images.contains(name)) {
        return "saved native image is unavailable: " + name;
      }
    }
    if (check_body) {
      if (std::string error = check_body(available_images); !error.empty()) {
        return error;
      }
    }
    return {};
  }
};

// The rest of the file, read without changing anything so that a cut or padded file is refused
// while the title still runs.
struct SnapshotBody {
  struct SavedHeap {
    u32 base = 0;
    bool physical = false;
    BaseHeap::PageState state;
  };
  struct SavedRegion {
    u32 space, base, size, protect;
    const u8* data;
  };
  std::vector<SavedHeap> heaps;
  std::vector<SavedRegion> regions;
  std::span<const u8> gfx_state, gfx_pages;
  Reader kernel;
  bool has_audio_clients = false;
  bool has_xma = false;
  bool has_cache_root = false;
  std::vector<std::pair<std::filesystem::path, std::span<const u8>>> caches;
  std::vector<ThreadRec> recs;
  std::vector<patches::GuestVariableBackup> guest_variables;

  std::string ValidateKernelBlock() {
    Reader check = kernel;
    if (check.AtEnd()) {
      return {};
    }
    const u32 pool_count = check.Get<u32>();
    if (!check.ok || pool_count > 64) {
      return "the file is damaged (thunks)";
    }
    for (u32 p = 0; p < pool_count; ++p) {
      (void)check.Get<u32>();  // code_base
      (void)check.Get<u32>();  // next_thunk_address
      const u32 free_count = check.Get<u32>();
      if (!check.ok || free_count > (1u << 20) ||
          !check.Take(size_t(free_count) * sizeof(u32))) {
        return "the file is damaged (thunks)";
      }
      const u32 thunk_count = check.Get<u32>();
      if (!check.ok || thunk_count > (1u << 20)) {
        return "the file is damaged (thunks)";
      }
      for (u32 t = 0; t < thunk_count; ++t) {
        (void)check.Get<u32>();  // addr
        const std::string image = check.Str();
        (void)check.Get<u64>();  // offset
        if (!check.ok || image.empty()) {
          return "the file is damaged (thunks)";
        }
      }
    }
    const Reader objects = check.Block();
    if (!check.ok || !objects.ok) {
      return "the file is damaged (objects)";
    }
    const u32 listener_count = check.Get<u32>();
    if (!check.ok || listener_count > 4096 ||
        !check.Take(size_t(listener_count) * sizeof(u32))) {
      return "the file is damaged (listeners)";
    }
    (void)check.Get<u8>();   // has_notified_startup
    (void)check.Get<u32>();  // signed_in_user_mask
    const u32 client_count = check.Get<u32>();
    if (!check.ok || client_count > APU::kMaxClients) {
      return "the file is damaged (audio clients)";
    }
    has_audio_clients = client_count > 0;
    std::array<bool, APU::kMaxClients> seen_clients{};
    for (u32 c = 0; c < client_count; ++c) {
      const auto record = check.Get<APU::ClientRecord>();
      if (!check.ok || record.index >= APU::kMaxClients || seen_clients[record.index]) {
        return "the file is damaged (audio clients)";
      }
      seen_clients[record.index] = true;
    }
    has_xma = check.Get<u8>() != 0;
    if (!check.ok) {
      return "the file is damaged (kernel)";
    }
    if (has_xma) {
      const u32 register_count = check.Get<u32>();
      const u8* registers = register_count == XMARegisterFile::kRegisterCount
                                ? check.Take(register_count * sizeof(u32))
                                : nullptr;
      const u32 bitmap_count = check.Get<u32>();
      const u8* bitmap = bitmap_count == (XMADecoder::kContextCount / 64)
                             ? check.Take(bitmap_count * sizeof(u64))
                             : nullptr;
      const u32 context_count = check.Get<u32>();
      const u8* contexts = context_count == XMADecoder::kContextCount
                               ? check.Take(context_count * sizeof(XMAContext::SavepointState))
                               : nullptr;
      if (!registers || !bitmap || !contexts) {
        return "the file has invalid XMA state sizes";
      }
    }
    if (!check.ok || !check.AtEnd()) {
      return "the file is damaged (kernel)";
    }
    return {};
  }

  std::string CheckTitlePrerequisites() const {
    if (!TitleState::GetActive()) return {};
    if (has_audio_clients && !State().GetAPU()) {
      return "the file has audio clients but this title has no APU";
    }
    if (has_xma && !State().GetAPU()) {
      return "the file has XMA state but this title has no APU";
    }
    return {};
  }

  std::string Read(Reader& in) {
    const u32 heap_count = in.Get<u32>();
    for (u32 i = 0; i < heap_count && in.ok; ++i) {
      SavedHeap& heap = heaps.emplace_back();
      heap.base = in.Get<u32>();
      heap.physical = in.Get<u8>();
      heap.state.unreserved_page_count = in.Get<u32>();
      const u32 pages = in.Get<u32>();
      if (const u8* p = in.Take(size_t(pages) * 8)) {
        heap.state.pages.resize(pages);
        std::memcpy(heap.state.pages.data(), p, size_t(pages) * 8);
      }
    }
    if (!in.ok) return "the file is damaged (heaps)";
    const u32 region_count = in.Get<u32>();
    for (u32 i = 0; i < region_count && in.ok; ++i) {
      SavedRegion region{};
      region.space = in.Get<u32>();
      region.base = in.Get<u32>();
      region.size = in.Get<u32>();
      region.protect = in.Get<u32>();
      region.data = in.Take(region.size);
      if (!region.data || region.space > 2) return "the file is damaged (regions)";
      regions.push_back(region);
    }
    if (!in.ok) return "the file is damaged (regions)";
    const u32 gfx_state_size = in.Get<u32>();
    if (const u8* p = in.Take(gfx_state_size)) gfx_state = {p, gfx_state_size};
    const u32 gfx_pages_size = in.Get<u32>();
    if (const u8* p = in.Take(gfx_pages_size)) gfx_pages = {p, gfx_pages_size};
    kernel = in.Block();
    has_cache_root = in.Get<u8>() != 0;
    const u32 cache_count = in.Get<u32>();
    if (cache_count > (1u << 20)) return "the file has too many cache files";
    for (u32 i = 0; i < cache_count && in.ok; ++i) {
      std::filesystem::path relative_path = rex::string::to_path(in.Str());
      const u32 size = in.Get<u32>();
      if (const u8* p = in.Take(size)) caches.emplace_back(std::move(relative_path), std::span{p, size});
    }
    const u32 rec_count = in.Get<u32>();
    for (u32 i = 0; i < rec_count && in.ok; ++i) {
      recs.push_back(GetRec(in));
    }
    u32 tag = in.Get<u32>();
    if (tag == kGuestVariables) {
      const u32 count = in.Get<u32>();
      if (count > 4096) return "the file has too many guest variable backups";
      for (u32 i = 0; i < count && in.ok; ++i) {
        auto name = in.Str();
        const u32 address = in.Get<u32>();
        const auto game_value = in.Str();
        const auto applied = in.Str();
        if ((game_value.size() != 1 && game_value.size() != 4) ||
            game_value.size() != applied.size()) {
          return "the file has an invalid guest variable backup";
        }
        guest_variables.push_back({std::move(name), address, {game_value.begin(), game_value.end()},
                                   {applied.begin(), applied.end()}});
      }
      tag = in.Get<u32>();
    }
    if (!in.ok || tag != kEnd || !in.AtEnd() || !kernel.ok) {
      return "the file is damaged (state)";
    }
    if (!has_cache_root && !caches.empty()) {
      return "the file has cache files without a cache root";
    }
    for (const auto& [relative_path, data] : caches) {
      if (!ValidCacheRelativePath(relative_path)) {
        return "the file has an invalid writable cache path";
      }
    }
    if (std::string error = ValidateKernelBlock(); !error.empty()) {
      return error;
    }
    return {};
  }
};

}  // namespace

std::string Check(const std::string& path) {
  const MappedSavepoint map(path);
  if (!map.error.empty()) return map.error;
  auto in = map.Read();
  SnapshotPrefix snapshot;
  if (std::string error = snapshot.Read(in); !error.empty()) return error;
  SnapshotBody body;
  if (std::string error = body.Read(in); !error.empty()) return error;
  if (std::string error = snapshot.CheckModules(); !error.empty()) return error;
  return body.CheckTitlePrerequisites();
}

bool RestoreXmaSavepoint(XMADecoder& decoder, const XMADecoder::SavepointState& state) {
  const bool was_paused = decoder.IsPaused();
  if (!was_paused) decoder.Pause();
  const bool restored = decoder.RestoreSavepoint(state);
  if (!was_paused) decoder.Resume();
  return restored;
}

bool LoadFile(const std::string& path, bool launch, rex::ScopeGuard* module_fence,
              const std::function<std::string()>& stop_title, std::string* refused) {
  const auto t0 = Clock::now();
  // Until stop_title has run nothing changed: report a refusal, the title keeps running.
  const auto refuse = [&](const std::string& why) {
    if (refused) *refused = why;
    return LoadError(why);
  };
  // One open serves the check and the load, so the file cannot be swapped between them.
  const MappedSavepoint map(path);
  if (!map.error.empty()) return refuse(map.error);
  auto in = map.Read();
  SnapshotPrefix snapshot;
  if (std::string error = snapshot.Read(in); !error.empty()) return refuse(error);
  SnapshotBody body;
  if (std::string error = body.Read(in); !error.empty()) return refuse(error);
  if (std::string error = snapshot.CheckModules(); !error.empty()) return refuse(error);
  if (std::string error = body.CheckTitlePrerequisites(); !error.empty()) return refuse(error);
  const auto& head = snapshot.head;
  auto& modules = snapshot.modules;
  auto& module_registry = static_cast<ModuleRegistry&>(State().GetModuleRegistry());
  GuestAddressSpace& mem = Memory();
  ThreadRegistry& registry = Registry();
  FunctionDispatcher* dispatcher = State().GetFunctionDispatcher();
  if (head.dpc_head != static_cast<Dispatcher&>(State().GetDPCQueue()).GetDPCListHead()) {
    return refuse("the kernel's DPC list moved (another boot order)");
  }
  if (stop_title) {
    if (std::string why = stop_title(); !why.empty()) return refuse(why);
  }
  // Park the audio worker before restoring clients: RestoreClients seeds each client's semaphore,
  // which can wake a guest callback. A callback may block while the saved thread state is not yet
  // installed, preventing SetPaused from reaching its worker fence and the graphics restore hook.
  APU* apu = State().GetAPU();
  const bool apu_was_paused = apu && apu->IsPaused();
  if (apu && !apu_was_paused && !apu->SetPaused(true)) {
    return LoadError("the audio worker stayed in a game callback");
  }
  struct ResumeAPU {
    APU* apu;
    bool resume;
    ~ResumeAPU() {
      if (resume) apu->SetPaused(false);
    }
  } resume_apu{apu, apu && !apu_was_paused};
  if (!registry.DropStoppedGuestThreads()) {
    return LoadError("a guest thread is still running");
  }
  // From here the boot's guest state is gone: a failure ends the title.
  if (!launch) REXSYS_INFO("[savepoint] rewind: draining graphics interrupts");
  dispatcher->HoldGraphicsInterrupts(true);
  struct Release {
    FunctionDispatcher* d;
    ~Release() { d->HoldGraphicsInterrupts(false); }
  } release{dispatcher};

  // File loads rebuild every XAM object. Join old receives while their guest buffers are
  // still mapped and their completions can release references in the original table.
  Table().RetireXAMObjects();
  // Retire host-only audio client state while parked, before guest heap replacement, so
  // abandoned-timeline clients cannot remain active or free addresses in the restored heap.
  if (apu) apu->RetireClientsForRestore();
  for (const auto& package : snapshot.packages) {
    REXSYS_INFO("[savepoint] load: content package {}: -> \\Device\\Content\\{} ({})",
                package.root_name, package.device_index, package.package_path);
  }
  if (!launch) REXSYS_INFO("[savepoint] rewind: preparing saved modules");
  if (std::string error =
          modules.Prepare(module_registry, Table(), State().GetContentManager(), snapshot.packages);
      !error.empty()) {
    return LoadError(error);
  }

  const auto native_images = GetNativeImages(module_registry);
  Reloc code, image_data;
  std::vector<TextWindows::Range> code_windows;
  for (const auto& [name, saved_base] : snapshot.images) {
    const auto image = std::ranges::find(native_images, name, &NativeImage::name);
    if (image == native_images.end()) return LoadError("saved native image is unavailable: " + name);
    const i64 delta = i64(image->base - saved_base);
    for (auto [lo, hi] : image->code) {
      code.r.push_back({lo - delta, hi - delta, delta});
      code_windows.push_back({lo - delta, hi - delta, delta});
    }
    for (auto [lo, hi] : image->data) {
      image_data.r.push_back({lo - delta, hi - delta, delta});
    }
  }

  // Guest memory: page tables, then committed regions and readable reserved bytes.
  for (const auto& saved : body.heaps) {
    BaseHeap* heap = saved.physical ? mem.GetPhysicalHeap() : mem.LookupHeap(saved.base);
    if (!heap || heap->GetHeapBase() != saved.base || !heap->RestorePageState(saved.state)) {
      return LoadError(std::format("heap {:08X} does not match", saved.base));
    }
  }
  const auto tables = mem.GetFunctionTableRanges();
  u64 bytes = 0;
  for (const auto& [space, base, size, protect, data] : body.regions) {
    const bool physical = space == 1;
    const bool reserved_bytes = space == 2;
    BaseHeap* heap = physical ? mem.GetPhysicalHeap() : mem.LookupHeap(base);
    if (!heap) {
      return LoadError("the file is damaged (regions)");
    }
    u8* dst = (physical ? mem.GetPhysicalMembase() : mem.GetVirtualMembase()) + base;
    if (reserved_bytes) {
      if (!rex::memory::Protect(dst, size, rex::memory::PageAccess::kReadWrite, nullptr)) {
        return LoadError(std::format("reserved region {:08X}+{:X} cannot be written", base,
                                     size));
      }
      std::memcpy(dst, data, size);
      bytes += size;
      continue;
    }
    if (!heap->Protect(base, size, kRW)) {
      return LoadError(std::format("region {:08X}+{:X} cannot be written", base, size));
    }
    // Function tables hold this process's host pointers: keep them.
    u64 at = base;
    const u64 end = u64(base) + size;
    while (at < end) {
      u64 next = end;
      bool skip = false;
      for (auto [lo, len] : physical ? decltype(tables){} : tables) {
        const u64 hi = u64(lo) + len;
        if (at >= lo && at < hi) {
          next = std::min(next, hi);
          skip = true;
        } else if (lo > at) {
          next = std::min<u64>(next, lo);
        }
      }
      if (!skip) {
        std::memcpy(dst + (at - base), data + (at - base), size_t(next - at));
      }
      at = next;
    }
    heap->Protect(base, size, protect);
    bytes += size;
  }
  for (BaseHeap* heap : AllHeaps()) {
    SyncHeapAccess(heap);
  }
  Reader& kernel = body.kernel;
  auto& recs = body.recs;
  std::vector<CacheFile> cache_files;
  cache_files.reserve(body.caches.size());
  for (const auto& [relative_path, data] : body.caches) {
    cache_files.push_back({relative_path, {data.begin(), data.end()}});
  }
  CacheRestoreTransaction cache_transaction;
  if (!cache_transaction.StageAndActivate(State().GetUserDataRoot(), body.has_cache_root,
                                          cache_files)) {
    return LoadError("writable cache partitions did not restore");
  }

  rex::Clock::RestoreGuestClock(head.ticks, head.time_base);
  dispatcher->SetGraphicsInterrupt(u32(head.gfx_interrupt), u32(head.gfx_interrupt >> 32));

  std::vector<FunctionDispatcher::ThunkPool> pools(kernel.Get<u32>());
  if (pools.size() > 64) {
    return LoadError("the file is damaged (thunks)");
  }
  for (auto& pool : pools) {
    pool.code_base = kernel.Get<u32>();
    pool.next_thunk_address = kernel.Get<u32>();
    pool.free_thunks.resize(std::min<u32>(kernel.Get<u32>(), 1u << 20));
    for (u32& a : pool.free_thunks) {
      a = kernel.Get<u32>();
    }
    pool.thunks.resize(std::min<u32>(kernel.Get<u32>(), 1u << 20));
    for (auto& [addr, func] : pool.thunks) {
      addr = kernel.Get<u32>();
      const std::string image = kernel.Str();
      const u64 offset = kernel.Get<u64>();
      func = reinterpret_cast<::PPCFunc*>(const_cast<void*>(FuncFromFile(image, offset)));
      if (!func) {
        return LoadError(std::format("procedure thunk target {}+{:X} is unavailable", image, offset));
      }
    }
  }
  if (!kernel.ok || !dispatcher->RestoreThunks(pools)) {
    return LoadError("procedure thunks did not restore");
  }

  std::vector<PendingThread> pending;
  std::function<std::string()> arm_timers;
  {
    Reader objects = kernel.Block();
    // Keep live module objects (and their native libraries) while replacing their guest handles.
    const auto live_objects = Table().GetAll();
    std::vector<PendingModule> pending_modules;
    // Keep the restored wait queues separate from the retired title's wait objects.
    if (std::string error = Table().RestoreState(
            objects, FileLoadHooks(pending, live_objects, pending_modules), /*reuse_owned=*/launch,
            &arm_timers, /*xam_already_retired=*/true);
        !error.empty()) {
      return LoadError("objects: " + error);
    }
    if (!modules.Rebind(module_registry, Table())) {
      return LoadError("module registry handles did not restore");
    }
    for (auto& saved : pending_modules) {
      saved.module->hmodule_ptr = saved.hmodule_ptr;
      saved.module->user.guest_xex_header = saved.guest_xex_header;
      saved.module->user.dependencies = std::move(saved.dependencies);
      // The dispatcher now owns the saved thunks. Future lookups can reuse them from its pools.
      saved.module->kernel.thunk_cache.clear();
      saved.module->user.thunk_cache.clear();
    }
  }
  NotificationBroadcaster::SavedState listeners;
  listeners.listeners.resize(std::min<u32>(kernel.Get<u32>(), 4096));
  for (u32& a : listeners.listeners) {
    a = kernel.Get<u32>();
  }
  listeners.has_notified_startup = kernel.Get<u8>();
  listeners.signed_in_user_mask = kernel.Get<u32>();
  std::vector<APU::ClientRecord> clients(std::min<u32>(kernel.Get<u32>(), 8));
  for (auto& c : clients) {
    c = kernel.Get<APU::ClientRecord>();
  }
  XMADecoder::SavepointState xma_state;
  const bool has_xma = kernel.Get<u8>() != 0;
  if (has_xma) {
    const u32 register_count = kernel.Get<u32>();
    const u8* registers = register_count == XMARegisterFile::kRegisterCount
                              ? kernel.Take(register_count * sizeof(u32))
                              : nullptr;
    const u32 bitmap_count = kernel.Get<u32>();
    const u8* bitmap = bitmap_count == (XMADecoder::kContextCount / 64)
                           ? kernel.Take(bitmap_count * sizeof(u64))
                           : nullptr;
    const u32 context_count = kernel.Get<u32>();
    const u8* contexts = context_count == XMADecoder::kContextCount
                             ? kernel.Take(context_count * sizeof(XMAContext::SavepointState))
                             : nullptr;
    if (!registers || !bitmap || !contexts) return LoadError("the file has invalid XMA state sizes");
    xma_state.context_bitmap.resize(bitmap_count);
    xma_state.contexts.resize(context_count);
    std::memcpy(xma_state.registers.data(), registers, register_count * sizeof(u32));
    std::memcpy(xma_state.context_bitmap.data(), bitmap, bitmap_count * sizeof(u64));
    std::memcpy(xma_state.contexts.data(), contexts,
                context_count * sizeof(XMAContext::SavepointState));
  }
  if (!kernel.ok) {
    return LoadError("the file is damaged (kernel)");
  }
  static_cast<NotificationBroadcaster&>(State().GetNotificationBroadcaster()).Restore(listeners);
  if (!clients.empty() && !apu) {
    return LoadError("audio clients did not register again");
  }
  if (apu && !apu->RestoreClients(clients)) {
    return LoadError("audio clients did not register again");
  }
  if (has_xma) {
    if (!apu) return LoadError("the file has XMA state but this title has no APU");
    // Only the XMA decoder must be parked while its registers and contexts are replaced. Pausing
    // the APU also waits for its Audio Worker, which can itself be parked during save-point load.
    const bool restored = RestoreXmaSavepoint(apu->GetXMADecoder(), xma_state);
    if (!restored) return LoadError("XMA decoder state does not fit this process");
  }
  {
    std::vector<u8> gfx_state(body.gfx_state.begin(), body.gfx_state.end());
    std::vector<u8> gfx_pages(body.gfx_pages.begin(), body.gfx_pages.end());
    if (!CallGraphicsHook(launch ? 2 : 1, gfx_state, gfx_pages)) {
      return LoadError("the GPU state did not restore");
    }
  }

  // Threads: rebuild each over its restored guest blocks and transplant any saved stack band.
  std::unordered_set<u32> unstarted;
  for (const auto& rec : recs) {
    if (rec.blocked == ThreadRec::kUnstarted) unstarted.insert(rec.thread_id);
  }
  RestoredThreadSuspensions suspensions(recs.size());
  bool start_restored_threads = false;
  // Cancel park frames before releasing the Mach suspensions during error unwinding.
  const rex::ScopeGuard cancel_restore([&] {
    if (start_restored_threads) return;
    std::lock_guard lock(g_parked_mutex);
    for (const auto& parked : g_parked) {
      parked->canceled.store(1, std::memory_order_release);
    }
  });
  {
    std::lock_guard lock(g_parked_mutex);
    g_parked.clear();
    for (const PendingThread& p : pending) {
      if (unstarted.contains(p.record.thread_id)) continue;
      auto parked = std::make_unique<Parked>();
      parked->thread_id = p.record.thread_id;
      g_parked.push_back(std::move(parked));
    }
  }
  for (ObjectPin& pin : Table().GetAll()) {
    if (pin.GetType() != ObjectType::kMutant) {
      continue;
    }
    auto& mutant = std::get<MutantObject>(pin.GetData());
    const u32 owner = mutant.owner_thread_id.load();
    const i32 holds = mutant.hold_count.load();
    if (!owner || holds <= 0) {
      continue;
    }
    const auto it = std::find_if(pending.begin(), pending.end(),
                                 [&](const PendingThread& p) { return p.record.thread_id == owner; });
    if (it == pending.end()) {
      continue;
    }
    if (Parked* pk = FindParked(it->record.thread_id)) {
      pk->mutants.push_back({std::move(pin), owner, holds, mutant.abandoned.load()});
    }
  }
  TitleRuntime& runtime = *TitleState::GetActive();
  for (const PendingThread& p : pending) {
    std::function<int(KernelThread&)> park;
    if (!unstarted.contains(p.record.thread_id)) park = ParkRestored;
    if (registry.AdoptRestored(KernelThread::FromSaveRecord(runtime, p.record, std::move(park))) !=
        X_STATUS_SUCCESS) {
      return LoadError(std::format("thread {:08X} was not recreated", p.record.handle));
    }
  }
  const u64 membase = reinterpret_cast<u64>(mem.GetVirtualMembase());
  const u64 landing = LandingAddress();
  u32 resumed = 0;
  for (const ThreadRec& rec : recs) {
    // By id: a running thread's handles may all be closed.
    const auto pending_it = std::find_if(pending.begin(), pending.end(), [&](const PendingThread& p) {
      return p.record.thread_id == rec.thread_id;
    });
    ThreadPin pin = pending_it == pending.end() ? ThreadPin{} : registry.Find(pending_it->record.thread_id);
    if (rec.blocked == ThreadRec::kUnstarted) {
      if (!pin || !(pin->GetCreationParams()->creation_flags & kXCreateSuspended) ||
          pin->GetSuspendCount() == 0) {
        return LoadError(std::format("thread {:08X} has no restored startup suspension", rec.handle));
      }
      continue;
    }
    Parked* pk = FindParked(rec.thread_id);
    if (!pin || !pk || !pin->GetThread() || !pin->GetThreadState()) {
      return LoadError(std::format("thread {:08X} has no restored thread", rec.handle));
    }
    if (rec.self_suspend) {
      if (pin->GetSuspendCount() == 0) {
        return LoadError(std::format("thread {:08X} lost its saved suspend", rec.handle));
      }
      pin->AdoptSelfSuspend();
    }
    pin->GetThread()->Resume();
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (!pk->ready.load(std::memory_order_acquire) && Clock::now() < until) {
      ::usleep(200);
    }
    if (!pk->ready.load(std::memory_order_acquire)) {
      return LoadError(std::format("thread {:08X} did not park", rec.handle));
    }
    PPCContext* ctx = pin->GetThreadState()->GetContext();
    const u64 new_top = (pk->fp - 65536) & ~15ull;
    const u64 stack_hi = reinterpret_cast<u64>(pthread_get_stackaddr_np(pthread_from_mach_thread_np(pk->port)));
    const u64 stack_lo = stack_hi - pthread_get_stacksize_np(pthread_from_mach_thread_np(pk->port));
    if (new_top - rec.band.size() < stack_lo + 65536) {
      return LoadError(std::format("thread {:08X} band does not fit its stack", rec.handle));
    }
    const i64 sd = i64(new_top - rec.band_top);
    if (rec.tls_lo && rec.tls_hi - rec.tls_lo != pk->tls.second - pk->tls.first) {
      return LoadError(std::format("thread {:08X} thread-local block size differs", rec.handle));
    }
    // Not the executable range: guest 64-bit sums land at 0x1_0xxxxxxx, right where it is mapped.
    // Code addresses move only where they are known to be code.
    // shortcut: the new thread's thread-locals start fresh (pointers into the block move, values
    // do not); copy the saved block too if a game keeps state there across the load.
    Reloc rl{{{rec.band_lo, rec.band_top, sd},
              {rec.tls_lo, rec.tls_hi, i64(pk->tls.first - rec.tls_lo)},
              {head.membase, head.membase + kArenaSize, i64(membase - head.membase)},
              {rec.ctx, rec.ctx + sizeof(PPCContext), i64(reinterpret_cast<u64>(ctx) - rec.ctx)}}};
    rl.r.insert(rl.r.end(), image_data.r.begin(), image_data.r.end());
    rl.guard_old = head.guard;
    rl.guard_new = u64(__stack_chk_guard);

    // The register file: saved values, this process's host pointers.
    {
      auto* keep_state = ctx->thread_state;
      auto* keep_stop = ctx->stop_requested;
      std::memcpy(static_cast<void*>(ctx), rec.ctx_bytes.data(), sizeof(PPCContext));
      ctx->thread_state = keep_state;
      ctx->stop_requested = keep_stop;
      ctx->detour_frame = reinterpret_cast<decltype(ctx->detour_frame)>(
          rl(reinterpret_cast<u64>(ctx->detour_frame)));
    }
    if (!suspensions.Suspend(pk->port)) {
      return LoadError(std::format("thread {:08X} did not suspend", rec.handle));
    }
    u8* dst = reinterpret_cast<u8*>(new_top - rec.band.size());
    std::memcpy(dst, rec.band.data(), rec.band.size());
    std::vector<bool> moved(rec.band.size() / 8);  // a moved data pointer can land in a text window
    for (size_t o = 0; o + 8 <= rec.band.size(); o += 8) {
      u64 v;
      std::memcpy(&v, dst + o, 8);
      const u64 n = rl(v);
      moved[o / 8] = n != v;
      std::memcpy(dst + o, &n, 8);
    }
    // Return addresses: walk the frame records (now in the new band) from the innermost frame.
    TextWindows tw(code_windows);
    tw.Add(arm_thread_state64_get_pc(rec.gp));
    std::vector<u64> ret_slots;
    for (u64 r = rl(arm_thread_state64_get_fp(rec.gp)); r && r != rec.record + sd;) {
      if (r < new_top - rec.band.size() || r + 16 > new_top) {
        return LoadError(std::format("thread {:08X} frame record {:X} outside its band",
                                     rec.handle, r));
      }
      auto* fr = reinterpret_cast<u64*>(r);
      tw.Add(fr[1]);
      ret_slots.push_back(r + 8);
      fr[1] = code(fr[1]);
      r = fr[0];
    }
    for (u64 a = new_top - rec.band.size(); a + 8 <= new_top; a += 8) {
      if (moved[(a - (new_top - rec.band.size())) / 8] ||
          std::find(ret_slots.begin(), ret_slots.end(), a) != ret_slots.end()) {
        continue;
      }
      u64 v;
      std::memcpy(&v, reinterpret_cast<void*>(a), 8);
      if (const u64 n = tw.Relocate(v, true); n != v) {
        std::memcpy(reinterpret_cast<void*>(a), &n, 8);
      }
    }
    auto* record = reinterpret_cast<u64*>(rec.record + sd);  // the oldest frame returns to the park
    record[0] = pk->fp;
    record[1] = landing;
    arm_thread_state64_t gp = rec.gp;
    for (int r = 0; r < 29; ++r) {
      gp.__x[r] = rl(gp.__x[r]);
    }
    // Resumed inside native C++ (blocked 2): its callee-saved registers hold executable pointers.
    // shortcut: only x19-x28 move, not exe pointers the native frame spilled to its stack.
    if (rec.blocked == 2) {
      for (int r = 19; r <= 28; ++r) {
        if (gp.__x[r] == rec.gp.__x[r]) gp.__x[r] = code(gp.__x[r]);  // rl already moved data pointers
      }
    } else {
      for (int r = 19; r <= 28; ++r) {
        if (gp.__x[r] == rec.gp.__x[r]) {
          gp.__x[r] = tw.Relocate(gp.__x[r], true);
        }
      }
    }
    arm_thread_state64_set_fp(gp, rl(arm_thread_state64_get_fp(rec.gp)));
    arm_thread_state64_set_sp(gp, rl(arm_thread_state64_get_sp(rec.gp)));
    arm_thread_state64_set_lr_fptr(gp, reinterpret_cast<void*>(code(arm_thread_state64_get_lr(rec.gp))));
    u64 pc = code(arm_thread_state64_get_pc(rec.gp));
    if (rec.blocked == ThreadRec::kImportEntry) {
      pc = reinterpret_cast<u64>(dlsym(RTLD_DEFAULT, rec.import.c_str()));
      if (!pc) {
        return LoadError(std::format("thread {:08X} waits in missing import {}", rec.handle, rec.import));
      }
    }
    arm_thread_state64_set_pc_fptr(gp, reinterpret_cast<void*>(pc));
    arm_neon_state64_t neon = rec.neon;
    if (!suspensions.Install(gp, neon)) {
      return LoadError(std::format("thread {:08X} state was refused", rec.handle));
    }
    ++resumed;
  }
  if (std::string error = arm_timers(); !error.empty()) return LoadError(error);
  auto& dispatch = static_cast<Dispatcher&>(State().GetDPCQueue());
  if (dispatch.HasQueuedDPCs()) dispatch.PostDrain();
  if (module_fence) module_fence->Reset();
  if (!launch) State().SetRetiringGuestThreads(false);
  patches::RestoreGuestVariableBackups(body.guest_variables);
  // Every band is in place: commit staged cache rollback backup and start threads together.
  cache_transaction.Commit();
  start_restored_threads = true;
  suspensions.Start();
  REXSYS_INFO("[savepoint] loaded {}: {} MB, {} threads, {:.0f} ms", path, bytes >> 20, resumed,
              std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
  return true;
}

bool LoadAtLaunch(const std::string& path) {
  return LoadFile(path, true);
}

}  // namespace rex::kernel::savepoint
