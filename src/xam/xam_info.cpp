/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <vector>
#include <string>
#include <chrono>
#include <rex/launch_request.h>
#include "xam/xam_state.h"
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/title_runtime.h>
#include <rex/platform/thread.h>
#include <rex/ppc/call.h>
#include "xam/xam_ui.h"
#include "xam/system_link.h"
#include <rex/logging/log_category.h>
#include "xam/categories.h"
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/module.h>
#include <rex/types.h>
#include <rex/string/text.h>
#include <rex/string/path.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/guest_allocator.h>
#include <rex/kernel/heap.h>
#include "xam/enumerator_object.h"
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/types/status.h>
#include "xam/stub_log.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

#include <cstdlib>
#include <atomic>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>

#include <rex/filesystem/file_system.h>
#include <rex/kernel/object/event_object.h>
#include <rex/result.h>
#include <format>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/types/xex.h>
#include <rex/kernel/object/object_table.h>
#include "xam/xam_bodies.h"

namespace rex {
namespace xam {

using namespace rex::kernel;

u32 XamFeatureEnabled_entry([[maybe_unused]] u32 unk) {
  return 0;
}

u8 g_schema_bin[] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x2C, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00,
    0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18,
};

struct XAMSchema {
  be_u32 data_ptr;
  be_u32 size;
};
REX_STATIC_ASSERT_SIZE(XAMSchema, 8);

u32 XamGetOnlineSchema_entry() {
  rex::xam::XAMState& xam = CurrentXAM();
  u32 schema_address = xam.GetOnlineSchemaAddress();

  if (!schema_address) {
    schema_address = CurrentTitle().heap.SystemHeapAlloc(sizeof(XAMSchema) + sizeof(g_schema_bin));
    xam.SetOnlineSchemaAddress(schema_address);
    auto* info = CurrentTitle().membase.TranslateVirtual<XAMSchema*>(schema_address);
    std::memcpy(info + 1, g_schema_bin, sizeof(g_schema_bin));
    info->data_ptr = schema_address + sizeof(XAMSchema);
    info->size = static_cast<u32>(sizeof(g_schema_bin));
  }

  return schema_address;
}

struct LocalDateTime {
  u32 year;
  u32 month;
  u32 day;
  u32 hour;
  u32 minute;
};

static LocalDateTime ToLocalDateTime(u64 filetime) {
#if REX_PLATFORM_WIN32
  FILETIME t;
  t.dwHighDateTime = filetime >> 32;
  t.dwLowDateTime = static_cast<u32>(filetime);

  SYSTEMTIME st = {};
  SYSTEMTIME local_st = {};
  FileTimeToSystemTime(&t, &st);
  SystemTimeToTzSpecificLocalTime(nullptr, &st, &local_st);
  return {local_st.wYear, local_st.wMonth, local_st.wDay, local_st.wHour, local_st.wMinute};
#else
  constexpr i64 kUnixEpochFiletime = 116444736000000000;
  constexpr i64 kFiletimeTicksPerSecond = 10000000;
  const i64 ticks = static_cast<i64>(filetime) - kUnixEpochFiletime;
  i64 seconds = ticks / kFiletimeTicksPerSecond;
  if (ticks % kFiletimeTicksPerSecond < 0) {
    --seconds;
  }
  const auto time = static_cast<std::time_t>(seconds);
  std::tm local = {};
  localtime_r(&time, &local);
  return {static_cast<u32>(local.tm_year + 1900), static_cast<u32>(local.tm_mon + 1),
          static_cast<u32>(local.tm_mday), static_cast<u32>(local.tm_hour),
          static_cast<u32>(local.tm_min)};
#endif
}

void XamFormatDateString_entry([[maybe_unused]] u32 unk, u64 filetime, MappedVoid output_buffer,
                               u32 output_count) {
  std::memset(output_buffer, 0, output_count * sizeof(char16_t));

  const LocalDateTime local = ToLocalDateTime(filetime);
  auto str =
      rex::string::ToUTF16(std::format("{:02d}/{:02d}/{}", local.month, local.day, local.year));
  rex::string::CopyAndSwapTruncating(output_buffer.As<char16_t*>(), str, output_count);
}

void XamFormatTimeString_entry([[maybe_unused]] u32 unk, u64 filetime, MappedVoid output_buffer,
                               u32 output_count) {
  std::memset(output_buffer, 0, output_count * sizeof(char16_t));

  const LocalDateTime local = ToLocalDateTime(filetime);
  auto str = rex::string::ToUTF16(std::format("{:02d}:{:02d}", local.hour, local.minute));
  rex::string::CopyAndSwapTruncating(output_buffer.As<char16_t*>(), str, output_count);
}

u32 BuildResourceLocator(u64 module, std::u16string_view container, std::u16string_view resource,
                         MappedVoid buffer_ptr, u32 buffer_count) {
  std::u16string path;
  if (!module) {
    path = rex::string::ToUTF16(std::format(
        "file://media:/{}.xzp#{}", rex::string::ToUTF8(container), rex::string::ToUTF8(resource)));
    REXXAM_DEBUG("XamBuildResourceLocator({0}) returning locator to local file {0}.xzp",
                 rex::string::ToUTF8(container));
  } else {
    path = rex::string::ToUTF16(std::format("section://{:X},{}#{}", static_cast<u32>(module),
                                            rex::string::ToUTF8(container),
                                            rex::string::ToUTF8(resource)));
  }
  rex::string::CopyAndSwapTruncating(buffer_ptr.As<char16_t*>(), path, buffer_count);
  return 0;
}

u32 XamBuildResourceLocator_entry(u64 module, MappedWString container, MappedWString resource,
                                  MappedVoid buffer_ptr, u32 buffer_count) {
  return BuildResourceLocator(module, container.GetValue(), resource.GetValue(), buffer_ptr,
                              buffer_count);
}

u32 XamBuildGamercardResourceLocator_entry(MappedWString filename, MappedVoid buffer_ptr,
                                           u32 buffer_count) {
  // Resources resolve to local .xzp files extracted from xam.xex.

  return BuildResourceLocator(0, u"gamercrd", filename.GetValue(), buffer_ptr, buffer_count);
}

u32 XamBuildSharedSystemResourceLocator_entry(MappedWString filename, MappedVoid buffer_ptr,
                                              u32 buffer_count) {
  return BuildResourceLocator(0, u"shrdres", filename.GetValue(), buffer_ptr, buffer_count);
}

u32 XamBuildLegacySystemResourceLocator_entry(MappedWString filename, MappedVoid buffer_ptr,
                                              u32 buffer_count) {
  return XamBuildSharedSystemResourceLocator_entry(filename, buffer_ptr, buffer_count);
}

u32 XamBuildXamResourceLocator_entry(MappedWString filename, MappedVoid buffer_ptr,
                                     u32 buffer_count) {
  return BuildResourceLocator(0, u"xam", filename.GetValue(), buffer_ptr, buffer_count);
}

u32 XamGetSystemVersion_entry() {
  return 0;
}

void XCustomRegisterDynamicActions_entry() {}

u32 XGetAVPack_entry() {
  REXXAM_TRACE(
      "XGetAVPack -> "
      "6");
  return 6;
}

u32 GetGameRegion() {
  return 0xFFFFu;
}

u32 XGetGameRegion_entry() {
  return GetGameRegion();
}

u32 XGetLanguage_entry() {
  return static_cast<u32>(CurrentXAM().GetUserLanguage());
}

u32 XamGetCurrentTitleId_entry() {
  auto module = CurrentTitle().objects.Get<kernel::ILoadedModule>(
      CurrentTitle().modules.GetExecutable().value_or(0));
  if (module) {
    return module->GetTitleID();
  }
  return 0;
}

u32 XamGetExecutionId_entry(MappedU32 info_ptr) {
  *info_ptr = 0;
  auto module = CurrentTitle().objects.Get<kernel::ILoadedModule>(
      CurrentTitle().modules.GetExecutable().value_or(0));
  u32 guest_hdr_ptr = 0;
  if (!module ||
      kernel::XFAILED(
          module->GetOptHeaderGuestAddress(kernel::kXEXHeaderExecutionInfo, &guest_hdr_ptr)) ||
      guest_hdr_ptr == 0) {
    return kernel::X_STATUS_NOT_FOUND;
  }

  *info_ptr = guest_hdr_ptr;
  return kernel::X_STATUS_SUCCESS;
}

u32 XamLoaderSetLaunchData_entry(MappedVoid data, u32 size) {
  auto& loader_data = CurrentXAM().GetLoaderState();
  loader_data.launch_data_present = size ? true : false;
  loader_data.launch_data.resize(size);
  std::memcpy(loader_data.launch_data.data(), data, size);
  return 0;
}

u32 XamLoaderGetLaunchDataSize_entry(MappedU32 size_ptr) {
  REXXAM_INFO("XamLoaderGetLaunchDataSize called, present={}", CurrentXAM().GetLoaderState().launch_data_present);
  if (!size_ptr) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  auto& loader_data = CurrentXAM().GetLoaderState();
  if (!loader_data.launch_data_present) {
    *size_ptr = 0;
    return kernel::X_ERROR_NOT_FOUND;
  }

  *size_ptr = static_cast<u32>(loader_data.launch_data.size());
  return kernel::X_ERROR_SUCCESS;
}

u32 XamLoaderGetLaunchData_entry(MappedVoid buffer_ptr, u32 buffer_size) {
  REXXAM_INFO("XamLoaderGetLaunchData called, size {}", buffer_size);
  auto& loader_data = CurrentXAM().GetLoaderState();
  if (!loader_data.launch_data_present) {
    return kernel::X_ERROR_NOT_FOUND;
  }

  u32 copy_size = std::min(static_cast<u32>(loader_data.launch_data.size()), buffer_size);
  std::memcpy(buffer_ptr, loader_data.launch_data.data(), copy_size);
  return kernel::X_ERROR_SUCCESS;
}

namespace {
constexpr int kQuickRelaunchLimit = 5;
constexpr long long kQuickRelaunchSeconds = 10;

// Readable text in launch data (games put an error message there before restarting): runs of 8+ printable bytes.
std::string LaunchDataText(const std::vector<u8>& data) {
  std::string out, run;
  auto flush = [&] {
    if (run.size() >= 8) out += (out.empty() ? "" : " | ") + run;
    run.clear();
  };
  for (u8 c : data) {
    if (c >= 0x20 && c < 0x7F) run += static_cast<char>(c); else flush();
  }
  flush();
  if (out.size() > 600) out.resize(600);
  return out;
}

// Counts launches that come quickly one after another across hand-overs (the environment survives execv).
bool QuickRelaunchLimitReached() {
  const long long now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count();
  const char* last = std::getenv("REX_LAST_LAUNCH_REQUEST_AT");
  const char* count = std::getenv("REX_QUICK_RELAUNCHES");
  int n = 0;
  if (last && now - std::atoll(last) <= kQuickRelaunchSeconds) n = (count ? std::atoi(count) : 0) + 1;
  setenv("REX_LAST_LAUNCH_REQUEST_AT", std::to_string(now).c_str(), 1);
  setenv("REX_QUICK_RELAUNCHES", std::to_string(n).c_str(), 1);
  return n >= kQuickRelaunchLimit;
}
}  // namespace

void XamLoaderLaunchTitle_entry(MappedString raw_name_ptr, u32 flags) {
  {
    auto& loader_data = CurrentXAM().GetLoaderState();
    loader_data.launch_flags = flags;

    if (raw_name_ptr) {
      std::string path(raw_name_ptr.GetValue());
      if (path.empty()) {
        loader_data.launch_path = "game:\\default.xex";
      } else {
        if (rex::string::utf8_find_name_from_guest_path(path) == path) {
          auto executable = CurrentTitle().objects.Get<kernel::ILoadedModule>(
              CurrentTitle().modules.GetExecutable().value_or(0));
          path = rex::string::utf8_join_guest_paths(
              rex::string::utf8_find_base_guest_path(executable->GetPath()), path);
        }
        loader_data.launch_path = path;
      }
      REXXAM_INFO("XamLoaderLaunchTitle: path '{}' flags {:#x}, data {} bytes, text: '{}'", loader_data.launch_path,
                  flags, loader_data.launch_data.size(), LaunchDataText(loader_data.launch_data));
      if (const uint16_t port = system_link::LastBindClash()) {
        REXXAM_ERROR("XamLoaderLaunchTitle: not restarting the title: network port {} is in use by another program, "
                     "probably another copy of this game. Close it and start this game again. The game's own message: '{}'",
                     port, LaunchDataText(loader_data.launch_data));
      } else if (QuickRelaunchLimitReached()) {
        REXXAM_ERROR("XamLoaderLaunchTitle: the title restarted itself {} times, each within {} s of the last; "
                     "stopping instead of starting it again. The game's own message: '{}'",
                     kQuickRelaunchLimit, kQuickRelaunchSeconds, LaunchDataText(loader_data.launch_data));
      } else {
        // The app hands over to the package's binary for this executable, if it has one, once the title ended.
        rex::RequestLaunch({loader_data.launch_path, flags, loader_data.launch_data_present, loader_data.launch_data});
      }
    } else {
      REXXAM_INFO("The title exits to the dashboard");
    }
  }

  // This function does not return.
  CurrentTitle().exit.TerminateTitle();
}

void XamLoaderTerminateTitle_entry() {
  // This function does not return.
  CurrentTitle().exit.TerminateTitle();
}

namespace {

constexpr u32 kXamAllocWorkspace = 0x10000000;
constexpr u32 kXamAllocSystem = 0x04000000;
constexpr u32 kXamAllocNoZero = 0x00100000;
constexpr u32 kXamAllocPhysical = 0x40000000;
constexpr u32 kXamAllocExZero = 0x40000000;
constexpr u32 kPhysicalBase = 0xA0000000;

}  // namespace

namespace {

u32 AllocHeapBlock(u32 flags, u32 size, MappedU32 out_ptr) {
  if (!out_ptr) {
    return kernel::X_E_INVALIDARG;
  }
  *out_ptr = 0;
  auto& xam = CurrentXAM();
  // Flags 0 selects the title workspace, as kXamAllocWorkspace does.
  if (flags != 0 && !(flags & (kXamAllocWorkspace | kXamAllocSystem))) {
    REXXAM_ERROR("XamAlloc: flags {:#010x} select no heap", flags);
    return kernel::kXEUnexpected;
  }
  if (flags & kXamAllocSystem) {
    const u32 address = xam.AllocHeap(size);
    if (!address) {
      REXXAM_WARN("XamAlloc: the XAM heap has no room for {:#x} bytes, flags {:#010x}", size,
                  flags);
      return kernel::kXEOutOfMemory;
    }
    *out_ptr = address;
    return kernel::X_E_SUCCESS;
  }
  Result<u32> address = CurrentTitle().workspace.Allocate(size, !(flags & kXamAllocNoZero));
  if (!address) {
    REXXAM_WARN("XamAlloc: the title workspace has no room for {:#x} bytes, flags {:#010x}", size,
                flags);
    return kernel::kXEOutOfMemory;
  }
  *out_ptr = *address;
  return kernel::X_E_SUCCESS;
}

}  // namespace

u32 XamAlloc_entry(u32 flags, u32 size, MappedU32 out_ptr) {
  return AllocHeapBlock(flags, size, out_ptr);
}

u32 XamAllocEx_entry(u32 attributes, u32 flags, u32 size, MappedU32 out_ptr) {
  if (!(flags & kXamAllocPhysical)) {
    return AllocHeapBlock(flags, size, out_ptr);
  }
  if (!out_ptr) {
    return kernel::X_E_INVALIDARG;
  }
  *out_ptr = 0;
  constexpr u32 kDefaultAlignmentShift = 0xC;
  u32 alignment_shift = (attributes >> 24) & 0xF;
  if (alignment_shift == 0) {
    alignment_shift = kDefaultAlignmentShift;
  }
  constexpr u32 kReadWrite = kernel::kMemoryProtectRead | kernel::kMemoryProtectWrite;
  constexpr u32 kProtect[4] = {kReadWrite | kernel::kMemoryProtectWriteCombine,
                               kReadWrite | kernel::kMemoryProtectNoCache, kReadWrite,
                               kReadWrite | kernel::kMemoryProtectWriteCombine};
  const u32 protect_index = (attributes >> 28) & 3;
  const u32 page_size = protect_index == 0 ? kernel::kPageSize64KiB : kernel::kPageSize4KiB;
  const u32 address = CurrentTitle().heap.AllocPhysical(size, page_size, kProtect[protect_index], 0,
                                                        0xFFFFFFFF, 1u << alignment_shift);
  if (!address) {
    REXXAM_WARN("XamAllocEx: no physical memory for {:#x} bytes, attributes {:#010x}", size,
                attributes);
    return kernel::kXEOutOfMemory;
  }
  if (attributes & kXamAllocExZero) {
    std::memset(CurrentTitle().membase.TranslateVirtual<u8*>(address), 0, size);
  }
  *out_ptr = address;
  return kernel::X_E_SUCCESS;
}

void XamFree_entry(MappedU32 ptr) {
  const u32 address = ptr.GetGuestAddress();
  if (!address) {
    return;
  }
  if (address >= kPhysicalBase) {
    if (CurrentTitle().heap.IsAddressMapped(address)) {
      CurrentTitle().heap.SystemHeapFree(address);
    }
    return;
  }
  if (CurrentXAM().FreeHeap(address)) {
    return;
  }
  CurrentTitle().workspace.Free(address);
}

u32 XamQueryLiveHiveW_entry([[maybe_unused]] MappedWString name,
                            [[maybe_unused]] MappedVoid out_buf, [[maybe_unused]] u32 out_size,
                            [[maybe_unused]] u32 type) {
  return kernel::X_STATUS_INVALID_PARAMETER_1;
}

u32 XamLoaderGetDvdTrayState_entry(MappedU32 out_state) {
  // 0 is tray open, 1 is tray closed with disc.
  if (out_state)
    *out_state = 1;
  return kernel::X_STATUS_SUCCESS;
}

namespace {
// Disc swap (idea from xenia-canary XamSwapDisc, BSD-3): every disc is a folder next to the game
// folder (data/game = boot disc, data/disc<N> = the others); a swap remounts game:/d:.
constexpr std::string_view kGamePartition = "\\Device\\Harddisk0\\Partition1";
std::mutex disc_mutex;
u32 current_disc = 0;
std::filesystem::path boot_root;  // the game folder mounted at start

u32 BootDisc() {
  auto module = CurrentTitle().objects.Get<kernel::ILoadedModule>(
      CurrentTitle().modules.GetExecutable().value_or(0));
  XEXOptExecutionInfo* info = nullptr;
  if (module) {
    module->OptHeader(XEXHeaderKey::kXEXHeaderExecutionInfo, &info);
  }
  return info && info->disc_number ? info->disc_number : 1;
}

// Host folder of disc `disc`: <game folder>/../disc<N> when it exists, else the game folder for
// the boot disc. Empty when the disc is missing.
std::filesystem::path DiscRoot(const std::filesystem::path& game_root, u32 disc, u32 boot_disc) {
  std::error_code ec;
  const auto base = game_root.has_filename() ? game_root : game_root.parent_path();
  auto own = base.parent_path() / ("disc" + std::to_string(disc));
  if (std::filesystem::is_directory(own, ec)) return own;
  if (disc == boot_disc && std::filesystem::is_directory(base, ec)) return base;
  return {};
}

u32 SwapDiscMedia(u32 disc_number) {
  std::lock_guard lock(disc_mutex);
  const u32 boot = BootDisc();
  if (!current_disc) current_disc = boot;
  if (disc_number == current_disc) return kernel::X_ERROR_SUCCESS;
  auto& fs = CurrentTitle().file_system;
  std::optional<filesystem::MountEntry> game;
  for (auto& m : fs.GetMounts()) {
    if (string::utf8_equal_case(m.path, kGamePartition)) game = m;
  }
  if (!game) {
    REXXAM_ERROR("XamSwapDisc({}): no game mount", disc_number);
    return kernel::X_ERROR_FUNCTION_FAILED;
  }
  if (boot_root.empty()) boot_root = game->source;
  const auto root = DiscRoot(boot_root, disc_number, boot);
  if (root.empty()) {
    REXXAM_ERROR("XamSwapDisc({}): no disc{} folder next to {}", disc_number, disc_number,
                 string::PathToUTF8(boot_root));
    return kernel::X_ERROR_FUNCTION_FAILED;
  }
  game->source = root;
  if (auto r = fs.Remount(*game); !r) {
    REXXAM_ERROR("XamSwapDisc({}): could not mount {}: {}", disc_number,
                 string::PathToUTF8(root), r.error().message);
    return kernel::X_ERROR_FUNCTION_FAILED;
  }
  REXXAM_INFO("XamSwapDisc: disc {} -> disc {} ({})", current_disc, disc_number,
              string::PathToUTF8(root));
  current_disc = disc_number;
  return kernel::X_ERROR_SUCCESS;
}
}  // namespace

// `runq live exec S cmd xam.swap_disc N`: the same swap the title's XamSwapDisc runs.
Result<void> RunSwapDiscCommand(std::string_view args) {
  if (!FindCurrentXAM()) {
    return Err(ErrorCategory::kRuntime, "no title is running");
  }
  const u32 disc = static_cast<u32>(std::strtoul(std::string(args).c_str(), nullptr, 10));
  if (!disc || SwapDiscMedia(disc) != kernel::X_ERROR_SUCCESS) {
    return Err(ErrorCategory::kRuntime, std::format("could not swap to disc '{}'", args));
  }
  return Ok();
}

// Every disc is already in the game folder, so no "insert disc" prompt; the completion event is
// always set (also on failure) so a title waiting on it never hangs.
u32 XamSwapDisc_entry(u32 disc_number, u32 completion_event,
                      [[maybe_unused]] u32 error_message_ptr) {
  const u32 result = SwapDiscMedia(disc_number);
  // XAM does not link the kernel: set the guest KEVENT through the object table.
  if (completion_event) {
    if (auto event = CurrentTitle().objects.Resolve<kernel::IGuestEvent>(completion_event)) {
      event->Set();
    }
  }
  return result;
}

void XamLoaderGetMediaInfoEx_entry(MappedU32 media_type, MappedU32 title_id, MappedU32 unk) {
  if (media_type) *media_type = 1;  // X_DVD_DISC_STATE XBOX_360_GAME_DISC
  if (title_id) *title_id = XamGetCurrentTitleId_entry();
  if (unk) *unk = 0;
}

void XamLoaderGetMediaInfo_entry(MappedU32 media_type, MappedU32 title_id) {
  XamLoaderGetMediaInfoEx_entry(media_type, title_id, MappedU32());
}

// Xenia's behaviour: report the disc verified and fire the completion callback. As a stub, r3
// kept the first argument, so BO2 saw a failure and re-ran the disc check every 2 s.
u32 XamMediaVerificationVerify_entry([[maybe_unused]] u32 unk, [[maybe_unused]] u32 overlapped,
                                     u32 callback) {
  if (callback) {
    // Through ICallingThread: XAM does not link the kernel library.
    if (auto* thread = CurrentTitle().threads.GetCallingThread()) {
      thread->EnqueueAPC(callback & ~1u, 0, 0, 0);
    }
  }
  return kernel::X_ERROR_SUCCESS;
}

// No dashboard app is active: report an empty X_DASH_APP_INFO (three zero words).
void XamGetActiveDashAppInfo_entry(MappedVoid dash_app) {
  if (dash_app) {
    std::memset(dash_app.As<u8*>(), 0, 12);
  }
}

// Title id classes, adapted from xenia-canary title_id_utils.h (BSD-3).
u32 XamIsSystemExperienceTitleId_entry(u32 id) {
  const u32 publisher = id >> 16;
  return publisher == 0x5848 || publisher == 0x584A || id == 0x584E07D1 || id == 0x584E07D2;
}

u32 XamIsSystemTitleId_entry(u32 id) {
  if (!id) return 1;
  if ((id >> 24) != 'X' || (id >> 16) == 0x5841) return (id >> 16) == 0xFFFE;
  return 1;
}

u32 XamIsXbox1TitleId_entry(u32 id) {
  if ((id >> 16) == 0xFFFE) return 1;
  if ((id >> 24) == 0xFF) return 0;
  return (id & 0x7FFF) < 0x7D0;
}

// 0xFFFE07D1 is the dashboard; titles here never run as the dash.
u32 XamIsCurrentTitleDash_entry() {
  return XamGetCurrentTitleId_entry() == 0xFFFE07D1u;
}

// A plain value; xenia also broadcasts a change notification nothing here listens to.
static std::atomic<u32> dash_context{0};

u32 XamSetDashContext_entry(u32 value) {
  dash_context = value;
  return 0;
}

u32 XamGetDashContext_entry() {
  return dash_context;
}

// UTF-16 code units of a guest string, a surrogate pair counting as two.
u32 lstrlenW_entry(MappedU16 string) {
  if (!string) return 0;
  u32 length = 0;
  while (string[length] != 0) ++length;
  return length;
}

// Relative 100 ns timeout for a wait: infinite (-1) gives a null pointer, else the written value.
u32 XapiFormatTimeOut_entry(MappedU64 result, u32 milliseconds) {
  if (milliseconds == 0xFFFFFFFFu || !result) return 0;
  *result = static_cast<u64>(-10000ll * static_cast<i64>(milliseconds));
  return result.GetGuestAddress();
}

}  // namespace xam
}  // namespace rex

REX_XAM_BODY(__imp__XamFeatureEnabled, rex::xam::XamFeatureEnabled_entry)
REX_XAM_BODY(__imp__XamGetOnlineSchema, rex::xam::XamGetOnlineSchema_entry)
REX_XAM_BODY(__imp__XamFormatDateString, rex::xam::XamFormatDateString_entry)
REX_XAM_BODY(__imp__XamFormatTimeString, rex::xam::XamFormatTimeString_entry)
REX_XAM_BODY(__imp__XamBuildResourceLocator, rex::xam::XamBuildResourceLocator_entry)
REX_XAM_BODY(__imp__XamBuildGamercardResourceLocator,
             rex::xam::XamBuildGamercardResourceLocator_entry)
REX_XAM_BODY(__imp__XamBuildSharedSystemResourceLocator,
             rex::xam::XamBuildSharedSystemResourceLocator_entry)
REX_XAM_BODY(__imp__XamBuildLegacySystemResourceLocator,
             rex::xam::XamBuildLegacySystemResourceLocator_entry)
REX_XAM_BODY(__imp__XamBuildXamResourceLocator, rex::xam::XamBuildXamResourceLocator_entry)
REX_XAM_BODY(__imp__XamGetSystemVersion, rex::xam::XamGetSystemVersion_entry)
REX_XAM_BODY(__imp__XCustomRegisterDynamicActions, rex::xam::XCustomRegisterDynamicActions_entry)
REX_XAM_BODY(__imp__XGetAVPack, rex::xam::XGetAVPack_entry)
REX_XAM_BODY(__imp__XGetGameRegion, rex::xam::XGetGameRegion_entry)
REX_XAM_BODY(__imp__XGetLanguage, rex::xam::XGetLanguage_entry)
REX_XAM_BODY(__imp__XamGetCurrentTitleId, rex::xam::XamGetCurrentTitleId_entry)
// Offline, the title logged on to Live is the running one.
REX_XAM_BODY(__imp__XNetLogonGetTitleID, rex::xam::XamGetCurrentTitleId_entry)
REX_XAM_BODY(__imp__XamGetExecutionId, rex::xam::XamGetExecutionId_entry)
REX_XAM_BODY(__imp__XamLoaderSetLaunchData, rex::xam::XamLoaderSetLaunchData_entry)
REX_XAM_BODY(__imp__XamLoaderGetLaunchDataSize, rex::xam::XamLoaderGetLaunchDataSize_entry)
REX_XAM_BODY(__imp__XamLoaderGetLaunchData, rex::xam::XamLoaderGetLaunchData_entry)
REX_XAM_BODY(__imp__XamLoaderLaunchTitle, rex::xam::XamLoaderLaunchTitle_entry)
REX_XAM_BODY(__imp__XamLoaderTerminateTitle, rex::xam::XamLoaderTerminateTitle_entry)
REX_XAM_BODY(__imp__XamAlloc, rex::xam::XamAlloc_entry)
REX_XAM_BODY(__imp__XamAllocEx, rex::xam::XamAllocEx_entry)
REX_XAM_BODY(__imp__XamFree, rex::xam::XamFree_entry)
REX_XAM_BODY(__imp__XamQueryLiveHiveW, rex::xam::XamQueryLiveHiveW_entry)
REX_XAM_BODY(__imp__XamLoaderGetDvdTrayState, rex::xam::XamLoaderGetDvdTrayState_entry)
REX_XAM_BODY(__imp__XamSwapDisc, rex::xam::XamSwapDisc_entry)
REX_XAM_BODY(__imp__XamLoaderGetMediaInfo, rex::xam::XamLoaderGetMediaInfo_entry)
REX_XAM_BODY(__imp__XamLoaderGetMediaInfoEx, rex::xam::XamLoaderGetMediaInfoEx_entry)
REX_XAM_BODY(__imp__XamGetActiveDashAppInfo, rex::xam::XamGetActiveDashAppInfo_entry)
REX_XAM_BODY(__imp__XamMediaVerificationVerify, rex::xam::XamMediaVerificationVerify_entry)
REX_XAM_BODY(__imp__XamIsSystemExperienceTitleId, rex::xam::XamIsSystemExperienceTitleId_entry)
REX_XAM_BODY(__imp__XamIsSystemTitleId, rex::xam::XamIsSystemTitleId_entry)
REX_XAM_BODY(__imp__XamIsXbox1TitleId, rex::xam::XamIsXbox1TitleId_entry)
REX_XAM_BODY(__imp__XamIsCurrentTitleDash, rex::xam::XamIsCurrentTitleDash_entry)
REX_XAM_BODY(__imp__XamSetDashContext, rex::xam::XamSetDashContext_entry)
REX_XAM_BODY(__imp__XamGetDashContext, rex::xam::XamGetDashContext_entry)
REX_XAM_BODY(__imp__lstrlenW, rex::xam::lstrlenW_entry)
REX_XAM_BODY(__imp__XapiFormatTimeOut, rex::xam::XapiFormatTimeOut_entry)
