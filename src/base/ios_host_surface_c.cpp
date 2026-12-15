// SPDX-License-Identifier: 0BSD
/**
 * @file        base/ios_host_surface_c.cpp
 * @brief       Process-wide C ABI backing store for the iOS SwiftUI/UIKit host CAMetalLayer.
 */

#include <rex/ui/ios_host_surface_c.h>
#include <rex/game_info.h>
#include <rex/launch_request.h>
#include <rex/memory_trim.h>

#include "base/app_state.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct GlobalIOSHostSurfaceStore {
  std::mutex mutex;
  RexIOSHostSurfaceSnapshot snapshot{};
  std::atomic<uint64_t> revision{0};
};

GlobalIOSHostSurfaceStore& Store() {
  static GlobalIOSHostSurfaceStore store;
  return store;
}

struct GlobalIOSLifecycleStore {
  std::mutex mutex;
  std::atomic<bool> shutdown_requested{false};
  std::atomic<bool> backgrounded{false};
  std::condition_variable foreground_cv;  // signalled on resume and on shutdown request
  void (*shutdown_handler)(rex::i32) = nullptr;
  std::string pending_relaunch_module;
  std::string pending_relaunch_args;
};

GlobalIOSLifecycleStore& LifecycleStore() {
  static GlobalIOSLifecycleStore store;
  return store;
}

struct MemoryTrimEntry {
  rex::MemoryTrimHandle handle = 0;
  rex::MemoryTrimCallback callback = nullptr;
  void* context = nullptr;
  bool removed = false;
  uint32_t active_invocations = 0;
  std::thread::id last_invoking_thread{};
};

struct GlobalMemoryTrimRegistry {
  std::mutex mutex;
  std::condition_variable done_cv;
  rex::MemoryTrimHandle next_handle = 1;
  std::vector<MemoryTrimEntry> entries;
};

GlobalMemoryTrimRegistry& TrimRegistry() {
  static GlobalMemoryTrimRegistry registry;
  return registry;
}

size_t SaturatingAdd(size_t a, size_t b) {
  const size_t max_val = std::numeric_limits<size_t>::max();
  return a > max_val - b ? max_val : a + b;
}

void CopyCString(const std::string& src, char* dst, size_t cap) {
  if (!dst || cap == 0) {
    return;
  }
  const size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
  if (n > 0) {
    std::memcpy(dst, src.data(), n);
  }
  dst[n] = '\0';
}

}  // namespace

namespace rex {

MemoryTrimHandle RegisterMemoryTrimCallback(MemoryTrimCallback callback, void* context) {
  if (!callback) {
    return 0;
  }
  auto& reg = TrimRegistry();
  std::lock_guard lock(reg.mutex);
  const MemoryTrimHandle handle = reg.next_handle++;
  if (reg.next_handle == 0) {
    reg.next_handle = 1;
  }
  MemoryTrimEntry entry;
  entry.handle = handle;
  entry.callback = callback;
  entry.context = context;
  reg.entries.push_back(entry);
  return handle;
}

void UnregisterMemoryTrimCallback(MemoryTrimHandle handle) {
  if (handle == 0) {
    return;
  }
  auto& reg = TrimRegistry();
  const auto self = std::this_thread::get_id();
  std::unique_lock lock(reg.mutex);
  auto find_entry = [&] {
    return std::find_if(reg.entries.begin(), reg.entries.end(),
                        [handle](const MemoryTrimEntry& e) { return e.handle == handle; });
  };
  auto it = find_entry();
  if (it == reg.entries.end()) {
    return;
  }
  it->removed = true;
  if (it->active_invocations == 0) {
    reg.entries.erase(it);
    return;
  }
  if (it->active_invocations == 1 && it->last_invoking_thread == self) {
    // Re-entrant unregister from inside the callback itself: the caller cleans up when done.
    return;
  }
  reg.done_cv.wait(lock, [&] {
    auto cur = find_entry();
    return cur == reg.entries.end() || cur->active_invocations == 0;
  });
  it = find_entry();
  if (it != reg.entries.end() && it->active_invocations == 0) {
    reg.entries.erase(it);
  }
}

}  // namespace rex

namespace rex::detail {

void SetIOSShutdownHandler(void (*handler)(i32 exit_code)) {
  auto& store = LifecycleStore();
  std::lock_guard lock(store.mutex);
  store.shutdown_handler = handler;
}

void ResetIOSShutdownState() {
  LifecycleStore().shutdown_requested.store(false, std::memory_order_release);
}

}  // namespace rex::detail

extern "C" {

REX_IOS_HOST_SURFACE_C_API void rex_ios_set_host_metal_layer(void* ca_metal_layer,
                                                             int32_t pixel_width,
                                                             int32_t pixel_height) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  store.snapshot.ca_metal_layer = ca_metal_layer;
  if (pixel_width > 0) {
    store.snapshot.pixel_width = pixel_width;
  }
  if (pixel_height > 0) {
    store.snapshot.pixel_height = pixel_height;
  }
  if (!(store.snapshot.backing_scale > 0.0f) || !std::isfinite(store.snapshot.backing_scale)) {
    store.snapshot.backing_scale = 1.0f;
  }
  const uint64_t rev = store.revision.fetch_add(1, std::memory_order_acq_rel) + 1;
  store.snapshot.revision = rev;
}

REX_IOS_HOST_SURFACE_C_API void rex_ios_set_host_metal_layer_scale(float backing_scale) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  if (std::isfinite(backing_scale) && backing_scale > 0.0f) {
    store.snapshot.backing_scale = backing_scale;
    const uint64_t rev = store.revision.fetch_add(1, std::memory_order_acq_rel) + 1;
    store.snapshot.revision = rev;
  }
}

REX_IOS_HOST_SURFACE_C_API void rex_ios_resize_host_metal_layer(int32_t pixel_width,
                                                                int32_t pixel_height) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  if (pixel_width <= 0 || pixel_height <= 0) {
    return;
  }
  if (store.snapshot.pixel_width == pixel_width && store.snapshot.pixel_height == pixel_height) {
    return;
  }
  store.snapshot.pixel_width = pixel_width;
  store.snapshot.pixel_height = pixel_height;
  const uint64_t rev = store.revision.fetch_add(1, std::memory_order_acq_rel) + 1;
  store.snapshot.revision = rev;
}

REX_IOS_HOST_SURFACE_C_API void rex_ios_clear_host_metal_layer(void) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  store.snapshot.ca_metal_layer = nullptr;
  store.snapshot.pixel_width = 0;
  store.snapshot.pixel_height = 0;
  const uint64_t rev = store.revision.fetch_add(1, std::memory_order_acq_rel) + 1;
  store.snapshot.revision = rev;
}

REX_IOS_HOST_SURFACE_C_API uint8_t rex_ios_get_host_metal_layer(RexIOSHostSurfaceSnapshot* out) {
  auto& store = Store();
  std::lock_guard lock(store.mutex);
  if (out) {
    *out = store.snapshot;
    out->revision = store.revision.load(std::memory_order_acquire);
  }
  return store.snapshot.ca_metal_layer != nullptr ? 1u : 0u;
}

REX_IOS_HOST_SURFACE_C_API uint64_t rex_ios_host_metal_layer_revision(void) {
  return Store().revision.load(std::memory_order_acquire);
}

REX_IOS_HOST_SURFACE_C_API void rex_ios_request_shutdown(void) {
  auto& store = LifecycleStore();
  store.shutdown_requested.store(true, std::memory_order_release);
  void (*handler)(rex::i32) = nullptr;
  {
    std::lock_guard lock(store.mutex);
    store.pending_relaunch_module.clear();
    store.pending_relaunch_args.clear();
    handler = store.shutdown_handler;
  }
  store.foreground_cv.notify_all();
  rex::ClearIncomingLaunch();
  (void)rex::TakeLaunchRequest();
#if !defined(_WIN32)
  unsetenv("REX_LAST_LAUNCH_REQUEST_AT");
  unsetenv("REX_QUICK_RELAUNCHES");
#endif
  if (handler) {
    handler(0);
  }
}

REX_IOS_HOST_SURFACE_C_API uint8_t rex_ios_is_shutdown_requested(void) {
  return LifecycleStore().shutdown_requested.load(std::memory_order_acquire) ? 1u : 0u;
}

REX_IOS_HOST_SURFACE_C_API void rex_ios_set_backgrounded(bool backgrounded) {
  auto& store = LifecycleStore();
  {
    // Store under the mutex so a waiter cannot miss the wake between its check and its wait.
    std::lock_guard lock(store.mutex);
    store.backgrounded.store(backgrounded, std::memory_order_release);
  }
  if (!backgrounded) {
    store.foreground_cv.notify_all();
  }
}

REX_IOS_HOST_SURFACE_C_API bool rex_ios_is_backgrounded(void) {
  return LifecycleStore().backgrounded.load(std::memory_order_acquire);
}

REX_IOS_HOST_SURFACE_C_API bool rex_ios_wait_while_backgrounded(void) {
  auto& store = LifecycleStore();
  const auto paused = [&store] {
    return store.backgrounded.load(std::memory_order_acquire) &&
           !store.shutdown_requested.load(std::memory_order_acquire);
  };
  if (!paused()) {
    return false;
  }
  std::unique_lock lock(store.mutex);
  store.foreground_cv.wait(lock, [&] { return !paused(); });
  return true;
}

REX_IOS_HOST_SURFACE_C_API void rex_ios_set_pending_relaunch(const char* target_module,
                                                             const char* args) {
  auto& store = LifecycleStore();
  std::lock_guard lock(store.mutex);
  if (!target_module || !*target_module) {
    store.pending_relaunch_module.clear();
    store.pending_relaunch_args.clear();
    return;
  }
  store.pending_relaunch_module = target_module;
  store.pending_relaunch_args = args ? args : "";
}

REX_IOS_HOST_SURFACE_C_API uint8_t rex_ios_take_pending_relaunch(char* out_module,
                                                                 size_t cap,
                                                                 char* out_args,
                                                                 size_t args_cap) {
  auto& store = LifecycleStore();
  std::string module;
  std::string args;
  {
    std::lock_guard lock(store.mutex);
    if (store.pending_relaunch_module.empty()) {
      CopyCString(module, out_module, cap);
      CopyCString(args, out_args, args_cap);
      return 0u;
    }
    module = std::move(store.pending_relaunch_module);
    args = std::move(store.pending_relaunch_args);
    store.pending_relaunch_module.clear();
    store.pending_relaunch_args.clear();
  }
  CopyCString(module, out_module, cap);
  CopyCString(args, out_args, args_cap);
  return 1u;
}

REX_IOS_HOST_SURFACE_C_API void rex_ios_set_game_registrar(void* fn) {
  rex::SetGameRegistrar(reinterpret_cast<rex::GameRegistrarFn>(fn));
}

REX_IOS_HOST_SURFACE_C_API size_t rex_ios_trim_memory(int level) {
  if (level <= 0) {
    return 0;
  }
  auto& reg = TrimRegistry();
  std::vector<rex::MemoryTrimHandle> snapshot_handles;
  {
    std::lock_guard lock(reg.mutex);
    snapshot_handles.reserve(reg.entries.size());
    for (const auto& entry : reg.entries) {
      if (!entry.removed && entry.callback) {
        snapshot_handles.push_back(entry.handle);
      }
    }
  }
  const auto self = std::this_thread::get_id();
  size_t total_freed = 0;
  for (rex::MemoryTrimHandle handle : snapshot_handles) {
    rex::MemoryTrimCallback cb = nullptr;
    void* ctx = nullptr;
    {
      std::lock_guard lock(reg.mutex);
      auto it = std::find_if(reg.entries.begin(), reg.entries.end(),
                             [handle](const MemoryTrimEntry& e) { return e.handle == handle; });
      if (it == reg.entries.end() || it->removed || !it->callback) {
        continue;
      }
      cb = it->callback;
      ctx = it->context;
      ++it->active_invocations;
      it->last_invoking_thread = self;
    }

    const size_t freed = cb(level, ctx);
    total_freed = SaturatingAdd(total_freed, freed);

    bool notify = false;
    {
      std::lock_guard lock(reg.mutex);
      auto it = std::find_if(reg.entries.begin(), reg.entries.end(),
                             [handle](const MemoryTrimEntry& e) { return e.handle == handle; });
      if (it != reg.entries.end()) {
        if (it->active_invocations > 0) {
          --it->active_invocations;
        }
        if (it->active_invocations == 0 && it->removed) {
          reg.entries.erase(it);
          notify = true;
        }
      }
    }
    if (notify) {
      reg.done_cv.notify_all();
    }
  }
  return total_freed;
}

}  // extern "C"
