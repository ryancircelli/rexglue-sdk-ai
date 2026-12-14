// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <rex/chrono.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>
#include <rex/settings_registry.h>

#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/host/immediate_drawer.h"
#include "gpu/xenos/host/presenter.h"
#include "gpu/xenos/host/surface.h"
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/xenos_settings.h"

namespace rex::gpu {
using UIDrawContext = rex::gpu::OverlayDrawContext;
using ImmediateDrawer = rex::gpu::OverlayDrawer;
using ImmediateTexture = rex::gpu::OverlayTexture;
using ImmediateTextureFilter = rex::gpu::OverlayTextureFilter;
using ImmediateDrawBatch = rex::gpu::OverlayBatch;
using ImmediateDraw = rex::gpu::OverlayDraw;

struct RawImage {
  uint32_t width = 0;
  uint32_t height = 0;
  size_t stride = 0;
  std::vector<uint8_t> data;
};
}  // namespace rex::gpu

namespace rex {
template <typename T>
using le = LE<T>;
template <typename T>
using be = BE<T>;
template <typename T>
constexpr auto countof(const T& value) {
  return CountOf(value);
}
}  // namespace rex

namespace rex::memory {
class Memory;
// The write-watch lock (leaf) runs invalidation callbacks, while the GPU thread holds the plugin's global
// recursive lock and then takes the watch lock: taking the global lock inside the callback inverts the order.
// So the callback only try-locks it and otherwise defers the range to the next global-lock acquisition.
inline std::recursive_mutex& MetalGlobalMutex() {
  static std::recursive_mutex mutex;
  return mutex;
}
struct MetalDeferredInvalidation {
  Memory* memory;
  uint32_t address;
  uint32_t length;
  bool exact;
};
inline std::mutex& MetalDeferredMutex() {
  static std::mutex mutex;
  return mutex;
}
inline std::vector<MetalDeferredInvalidation>& MetalDeferredList() {
  static std::vector<MetalDeferredInvalidation> list;
  return list;
}
inline std::atomic<bool>& MetalDeferredPending() {
  static std::atomic<bool> pending{false};
  return pending;
}
class Memory final : public IPhysicalWriteListener {
 public:
  explicit Memory(IPhysicalMemory& memory) : memory_(memory) {}

  IPhysicalMemory& physical() const { return memory_; }

  void SetWriteWatch(IPhysicalWriteWatch& watch) {
    write_watch_ = &watch;
    write_listener_ = watch.AddWriteListener(*this);
  }
  bool HasWriteWatch() const { return write_watch_ != nullptr; }

  template <typename T = uint8_t*>
  T TranslatePhysical(uint32_t address) const {
    using Value = std::remove_pointer_t<T>;
    if constexpr (std::is_const_v<Value>) {
      return reinterpret_cast<T>(rex::gpu::GetPhysicalToEndForRead<Value>(memory_, address));
    } else {
      auto span = memory_.GetWritablePhysicalSpan(
          {address & rex::gpu::kPhysicalAddressMask,
           rex::gpu::kPhysicalAddressMask + 1 - (address & rex::gpu::kPhysicalAddressMask)});
      return span ? reinterpret_cast<T>(span->data()) : nullptr;
    }
  }

  uint8_t* physical_membase() const { return TranslatePhysical<uint8_t*>(0); }
  uint8_t* TranslatePhysical(uint32_t a) const { return TranslatePhysical<uint8_t*>(a); }

  using InvalidationCallback = std::pair<uint32_t, uint32_t> (*)(void*, uint32_t, uint32_t, bool);
  void* RegisterPhysicalMemoryInvalidationCallback(InvalidationCallback callback, void* context) {
    auto entry = std::make_unique<CallbackEntry>();
    entry->callback = callback;
    entry->context = context;
    CallbackEntry* result = entry.get();
    callbacks_.push_back(std::move(entry));
    return result;
  }
  void UnregisterPhysicalMemoryInvalidationCallback(void* handle) {
    std::erase_if(callbacks_, [handle](const auto& entry) { return entry.get() == handle; });
  }
  void EnablePhysicalMemoryAccessCallbacks(uint32_t start, uint32_t length, bool, bool) {
    if (write_watch_) write_watch_->WatchPhysicalWrites({start, length});
  }
  void SetPhysicalReadWatchCallback(IPhysicalWriteWatch::ReadWatchHandler handler, void* context) {
    if (write_watch_) write_watch_->SetReadWatchHandler(handler, context);
  }
  void WatchPhysicalReads(uint32_t start, uint32_t length, bool watch) {
    if (write_watch_) write_watch_->WatchPhysicalReads({start, length}, watch);
  }

  ~Memory() {
    std::lock_guard<std::mutex> lock(MetalDeferredMutex());
    std::erase_if(MetalDeferredList(), [this](const auto& d) { return d.memory == this; });
  }

  PhysicalRange OnPhysicalWrite(PhysicalRange range, bool exact) override {
    std::unique_lock<std::recursive_mutex> global(MetalGlobalMutex(), std::try_to_lock);
    if (!global.owns_lock()) {
      std::lock_guard<std::mutex> lock(MetalDeferredMutex());
      MetalDeferredList().push_back({this, range.address, range.length, exact});
      MetalDeferredPending().store(true, std::memory_order_release);
      return range;
    }
    return RunCallbacks(range, exact);
  }

  PhysicalRange RunCallbacks(PhysicalRange range, bool exact) {
    uint32_t first = range.address;
    uint32_t end = range.address + range.length;
    for (const auto& entry : callbacks_) {
      const auto changed = entry->callback(entry->context, range.address, range.length, exact);
      first = std::min(first, changed.first);
      end = std::max(end, changed.first + changed.second);
    }
    return {first, end - first};
  }

 private:
  struct CallbackEntry {
    InvalidationCallback callback = nullptr;
    void* context = nullptr;
  };
  IPhysicalMemory& memory_;
  IPhysicalWriteWatch* write_watch_ = nullptr;
  ScopeGuard write_listener_;
  std::vector<std::unique_ptr<CallbackEntry>> callbacks_;
};
}  // namespace rex::memory

namespace rex::thread {
using namespace rex::platform;
using global_unique_lock_type = std::unique_lock<std::recursive_mutex>;
class global_critical_region {
 protected:
  global_unique_lock_type AcquireDirect() const {
    global_unique_lock_type lock(rex::memory::MetalGlobalMutex());
    if (rex::memory::MetalDeferredPending().load(std::memory_order_acquire)) {
      std::vector<rex::memory::MetalDeferredInvalidation> list;
      {
        std::lock_guard<std::mutex> deferred(rex::memory::MetalDeferredMutex());
        list.swap(rex::memory::MetalDeferredList());
        rex::memory::MetalDeferredPending().store(false, std::memory_order_release);
      }
      for (const auto& d : list) {
        d.memory->RunCallbacks({d.address, d.length}, d.exact);
      }
    }
    return lock;
  }
};
template <typename Rep, typename Period>
void Sleep(std::chrono::duration<Rep, Period> duration) {
  rex::platform::SleepFor(duration);
}
}  // namespace rex::thread

namespace rex::chrono {
using Clock = rex::Clock;
}

#include "metal_cvar_compat.h"

#ifndef REXCVAR_DECLARE
#define REXCVAR_DECLARE(type, name) extern MetalCvarRef<type>& metal_cvar_##name
#endif
#ifndef REXCVAR_GET
#define REXCVAR_GET(name) metal_cvar_##name.Get()
#endif
#ifndef REXCVAR_DEFINE_BOOL
#define REXCVAR_DEFINE_BOOL(name, value, category, description) \
  MetalCvarRef<bool>& metal_cvar_##name = MetalCvarMake<bool>(#name, value)
#define REXCVAR_DEFINE_INT32(name, value, category, description) \
  MetalCvarRef<int32_t>& metal_cvar_##name = MetalCvarMake<int32_t>(#name, value)
#define REXCVAR_DEFINE_UINT32(name, value, category, description) \
  MetalCvarRef<uint32_t>& metal_cvar_##name = MetalCvarMake<uint32_t>(#name, value)
#define REXCVAR_DEFINE_INT64(name, value, category, description) \
  MetalCvarRef<int64_t>& metal_cvar_##name = MetalCvarMake<int64_t>(#name, value)
#define REXCVAR_DEFINE_UINT64(name, value, category, description) \
  MetalCvarRef<uint64_t>& metal_cvar_##name = MetalCvarMake<uint64_t>(#name, value)
#define REXCVAR_DEFINE_DOUBLE(name, value, category, description) \
  MetalCvarRef<double>& metal_cvar_##name = MetalCvarMake<double>(#name, value)
#define REXCVAR_DEFINE_STRING(name, value, category, description) \
  MetalCvarRef<std::string>& metal_cvar_##name = MetalCvarMake<std::string>(#name, value)
#endif

#include <cstdlib>
namespace rex {
template <typename... Args>
[[noreturn]] inline void FatalError(const char* message, Args&&...) {
  REXLOG_ERROR("FATAL: {}", message);
  std::abort();
}
inline void FatalError(const std::string& message) { FatalError(message.c_str()); }
}  // namespace rex

#include <rex/string/text.h>
#define REXPACKEDSTRUCT(name, value) struct __attribute__((packed)) name value
namespace rex {
inline std::string path_to_utf8(const std::filesystem::path& p) { return string::PathToUTF8(p); }
inline std::u16string path_to_utf16(const std::filesystem::path& p) { return string::PathToUTF16(p); }
}  // namespace rex

#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>
#include <rex/logging/logger.h>
#include <spdlog/fmt/fmt.h>
#define assert_null(value) REX_ASSERT((value) == nullptr)
namespace rex::gpu::v10 {
namespace ui = ::rex::gpu;
}
