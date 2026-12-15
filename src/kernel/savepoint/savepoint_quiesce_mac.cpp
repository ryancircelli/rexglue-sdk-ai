// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_quiesce_mac.cpp
 * @brief       Savepoint thread quiescing, stack capture, Mach-O image helpers, park frame, and cache transactions (macOS)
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
#include <rex/ppc/recompiled_code.h>
#include <rex/string/text.h>
#include <rex/xam/content_manager.h>

#include "kernel/apu.h"
#include "kernel/dispatcher.h"
#include "kernel/notification_broadcaster.h"
#include "kernel/object_table.h"
#include "kernel/rexkernel_module.h"
#include "kernel/savepoint/frame_symbols.h"
#include "kernel/savepoint/module_state.h"
#include "kernel/savepoint/restored_thread_suspensions_mac.h"
#include "kernel/savepoint/savepoint_internal.h"
#include "kernel/savepoint/savepoint_internal_mac.h"
#include "kernel/savepoint/slot_writer.h"
#include "kernel/savepoint/state_stream.h"
#include "kernel/thread_registry.h"
#include "kernel/title_state.h"
#include "kernel/xma/decoder.h"

namespace rex::kernel::savepoint {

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
  std::vector<std::filesystem::path> binaries;
  std::error_code ec;
  // An iOS app keeps its libraries in Frameworks/, as .dylib files or .framework bundles.
  for (const auto& folder : {dir, dir / "Frameworks"}) {
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
      const auto& path = entry.path();
      if (path.extension() == ".dylib") binaries.push_back(path);
      if (path.extension() == ".framework") binaries.push_back(path / path.stem());
    }
  }
  for (const auto& binary : binaries) {
    std::string file = binary.filename().string();
    // A .framework binary has no lib prefix (rexgpu-xenos-metal.framework/rexgpu-xenos-metal).
    if (file.starts_with("lib"))
      file.erase(0, 3);
    // Host-only driver/support dylibs never hold recompiled guest code or appear on quiesced
    // guest stacks; excluding them lets dylib-swap A/B GPU/UI/APU/HID changes against golden
    // savepoints without weakening guest-code build matching.
    if (file.starts_with("rexgpu") || file.starts_with("rexui") || file.starts_with("rexapu") ||
        file.starts_with("rexhid") || file.starts_with("SDL") || file.starts_with("Tracy") ||
        file.starts_with("usb")) {
      continue;
    }
    std::vector<u8> head(64 * 1024);
    FILE* f = std::fopen(binary.c_str(), "rb");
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


bool InRanges(u64 address, const std::vector<std::pair<u64, u64>>& ranges) {
  return std::ranges::any_of(ranges, [address](const auto& range) {
    return address >= range.first && address < range.second;
  });
}

std::mutex g_tls_mutex;
std::unordered_map<u32, std::pair<u64, u64>> g_tls;  // guest thread id -> its block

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

}  // namespace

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


bool LookupTlsBlock(u32 thread_id, std::pair<u64, u64>& out) {
  std::lock_guard lock(g_tls_mutex);
  if (auto it = g_tls.find(thread_id); it != g_tls.end()) {
    out = it->second;
    return true;
  }
  return false;
}

void StoreTlsBlock(u32 thread_id, std::pair<u64, u64> block) {
  std::lock_guard lock(g_tls_mutex);
  g_tls[thread_id] = block;
}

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
    rec.blocked = ThreadBlockedKind::kImportBl;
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
    rec.blocked = rec.import.empty() ? ThreadBlockedKind::kImportBl : ThreadBlockedKind::kImportEntry;
    rec.gp = at_i0;
    // FPCR/FPSR are thread state, not unwindable callee-saved registers. Preserve them from the
    // parked thread while using the unwound D8-D15 values for the guest frame.
    neon_i0.__fpcr = neon.__fpcr;
    neon_i0.__fpsr = neon.__fpsr;
    rec.neon = neon_i0;
    arm_thread_state64_set_fp(rec.gp, f[i0].fp);
    arm_thread_state64_set_sp(rec.gp, f[i0].sp);
    if (guest_poll) {
      rec.blocked = ThreadBlockedKind::kGuestPoll;
      arm_thread_state64_set_pc_fptr(rec.gp, reinterpret_cast<void*>(f[i0].pc));
    } else if (cxx_wait) {
      // Its arguments are gone (caller-saved), so resume just after the call as if the wait
      // returned true: a spurious wake, which a condition wait's callers re-check.
      // shortcut: assumes native waits return bool/int "woken" and tolerate spurious wakes.
      rec.blocked = ThreadBlockedKind::kNativeWait;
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

std::string AnalyzeVmThread(X_HANDLE handle, mach_port_t port, const arm_thread_state64_t& gp,
                            const arm_neon_state64_t& neon, const VmThreadMark& mark, void* ctx,
                            ThreadRec& rec) {
  const u32 depth = mark.depth.load(std::memory_order_acquire);
  const u32 import_pc = mark.import_pc.load(std::memory_order_acquire);
  if (depth == 0) {
    return "not running guest code in the VM";
  }
  if (depth > 1) {
    return std::format("in guest code a host call entered (VM depth {})", depth);
  }
  if (!import_pc) {
    return "running guest code in the VM";
  }
  // The import is called again from its start, so it must not have run yet (held at the park
  // point) or only be waiting, as for an import call the recompiled path restarts at its bl.
  if (!mark.parked.load(std::memory_order_acquire) && !IsAtVdSwapSafePoint(handle) &&
      !StillWaiting(port, gp)) {
    return std::format("VM import {:08X} in transit at {}", import_pc,
                       Sym(arm_thread_state64_get_pc(gp)));
  }
  rec.blocked = ThreadBlockedKind::kVmImport;
  rec.gp = {};
  rec.gp.__x[2] = import_pc;
  rec.gp.__x[3] = mark.return_pc.load(std::memory_order_acquire);
  rec.neon = {};
  rec.neon.__fpcr = neon.__fpcr;
  rec.neon.__fpsr = neon.__fpsr;
  // No host stack is saved; one empty frame record keeps the file's band checks.
  rec.band.assign(16, 0);
  rec.band_lo = rec.record = 16;
  rec.band_top = 32;
  rec.ctx = reinterpret_cast<u64>(ctx);
  rec.ctx_bytes.assign(static_cast<const u8*>(ctx),
                       static_cast<const u8*>(ctx) + sizeof(PPCContext));
  return {};
}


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


namespace {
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


u64 LandingAddress() {
  return rex_sp_park(nullptr);
}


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


void NoteGuestThreadStart(u32 thread_id) {
  StoreTlsBlock(thread_id, ExeTlsBlock());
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
