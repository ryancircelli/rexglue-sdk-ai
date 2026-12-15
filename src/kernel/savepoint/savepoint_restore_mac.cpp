// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/savepoint_restore_mac.cpp
 * @brief       Savepoint file validation, loading, thread restoration, and tagged section reader (macOS)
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


namespace {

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


}  // namespace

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
  StoreTlsBlock(self.GetThreadID(), pk->tls);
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
    while (in.ok && tag != kEnd) {
      const u32 section_len = in.Get<u32>();
      const u8* section_bytes = in.Take(section_len);
      if (!section_bytes) {
        in.ok = false;
        break;
      }
      if (tag == kGuestVariables) {
        Reader sec{std::span<const u8>{section_bytes, section_len}};
        const u32 count = sec.Get<u32>();
        if (!sec.ok) return "the file is damaged (state)";
        if (count > 4096) return "the file has too many guest variable backups";
        for (u32 i = 0; i < count && sec.ok; ++i) {
          auto name = sec.Str();
          const u32 address = sec.Get<u32>();
          const auto game_value = sec.Str();
          const auto applied = sec.Str();
          if ((game_value.size() != 1 && game_value.size() != 4) ||
              game_value.size() != applied.size()) {
            return "the file has an invalid guest variable backup";
          }
          guest_variables.push_back({std::move(name), address, {game_value.begin(), game_value.end()},
                                     {applied.begin(), applied.end()}});
        }
        if (!sec.ok || !sec.AtEnd()) {
          return "the file is damaged (state)";
        }
      } else {
        REXSYS_INFO("[savepoint] skipping unknown optional section 0x{:08X} ({} bytes)", tag,
                    section_len);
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
    if (rec.blocked == ThreadBlockedKind::kUnstarted) unstarted.insert(rec.thread_id);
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
    if (rec.blocked == ThreadBlockedKind::kUnstarted) {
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
    if (rec.blocked == ThreadBlockedKind::kVmImport) {
      // No host frames: the VM calls the import again and runs on from its return address. The
      // entry returns to the landing with the park frame's fp, as an oldest game frame does.
      const VmResumeFn resume = VmResume();
      if (!resume) {
        return LoadError(std::format("thread {:08X} ran in the VM, which this title does not use",
                                     rec.handle));
      }
      arm_thread_state64_t gp{};
      gp.__x[0] = reinterpret_cast<u64>(ctx);
      gp.__x[1] = membase;
      gp.__x[2] = u32(rec.gp.__x[2]);
      gp.__x[3] = u32(rec.gp.__x[3]);
      arm_thread_state64_set_sp(gp, new_top);
      arm_thread_state64_set_fp(gp, pk->fp);
      arm_thread_state64_set_lr_fptr(gp, reinterpret_cast<void*>(landing));
      arm_thread_state64_set_pc_fptr(gp, reinterpret_cast<void*>(resume));
      arm_neon_state64_t neon{};
      neon.__fpcr = rec.neon.__fpcr;
      neon.__fpsr = rec.neon.__fpsr;
      if (!suspensions.Install(gp, neon)) {
        return LoadError(std::format("thread {:08X} state was refused", rec.handle));
      }
      ++resumed;
      continue;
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
    if (rec.blocked == ThreadBlockedKind::kNativeWait) {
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
    if (rec.blocked == ThreadBlockedKind::kImportEntry) {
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
