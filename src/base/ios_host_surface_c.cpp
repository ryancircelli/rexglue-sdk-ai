// SPDX-License-Identifier: 0BSD
/**
 * @file        base/ios_host_surface_c.cpp
 * @brief       Process-wide C ABI backing store for the iOS SwiftUI/UIKit host CAMetalLayer.
 */

#include <rex/ui/ios_host_surface_c.h>

#include <atomic>
#include <cmath>
#include <mutex>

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

}  // namespace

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

}  // extern "C"
