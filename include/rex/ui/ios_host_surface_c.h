// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/ios_host_surface_c.h
 * @brief       Pure C ABI for registering a SwiftUI/UIKit-hosted CAMetalLayer with rexbase on iOS.
 */

#ifndef REX_UI_IOS_HOST_SURFACE_C_H_
#define REX_UI_IOS_HOST_SURFACE_C_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#if defined(REX_BUILDING_BASE)
#define REX_IOS_HOST_SURFACE_C_API __declspec(dllexport)
#else
#define REX_IOS_HOST_SURFACE_C_API __declspec(dllimport)
#endif
#else
#define REX_IOS_HOST_SURFACE_C_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Snapshot of the iOS host CAMetalLayer registered by the SwiftUI/UIKit host view.
 */
typedef struct RexIOSHostSurfaceSnapshot {
  void* ca_metal_layer;
  int32_t pixel_width;
  int32_t pixel_height;
  float backing_scale;
  uint64_t revision;
} RexIOSHostSurfaceSnapshot;

/**
 * Registers the host-owned CAMetalLayer* and its drawable dimensions in physical pixels.
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_set_host_metal_layer(void* ca_metal_layer,
                                                             int32_t pixel_width,
                                                             int32_t pixel_height);

/**
 * Updates the backing content scale (e.g. 2.0 or 3.0 on Retina displays) for the host layer.
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_set_host_metal_layer_scale(float backing_scale);

/**
 * Updates the physical pixel dimensions of the registered host CAMetalLayer.
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_resize_host_metal_layer(int32_t pixel_width,
                                                                int32_t pixel_height);

/**
 * Clears the registered host CAMetalLayer (call when the host view disappears).
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_clear_host_metal_layer(void);

/**
 * Reads the current host surface snapshot. Returns 1 if a non-null CAMetalLayer is registered.
 */
REX_IOS_HOST_SURFACE_C_API uint8_t rex_ios_get_host_metal_layer(RexIOSHostSurfaceSnapshot* out);

/**
 * Returns the monotonic revision counter incremented whenever the host surface changes.
 */
REX_IOS_HOST_SURFACE_C_API uint64_t rex_ios_host_metal_layer_revision(void);

/**
 * Requests a clean in-process shutdown of the active title run from the iOS host (any thread).
 * Signals rex::app::RequestShutdown(0) and wakes the active UI wait loop so TitleApp::Run()
 * exits cleanly and runs TitleApp::Shutdown(). Also clears any pending companion-XEX relaunch.
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_request_shutdown(void);

/**
 * Returns 1 if an in-process shutdown was requested via rex_ios_request_shutdown() for the
 * current run, else 0. Reset at the start of App::Init().
 */
REX_IOS_HOST_SURFACE_C_API uint8_t rex_ios_is_shutdown_requested(void);

/**
 * Records a pending in-process title relaunch target (e.g. "default_mp.xex" or "default.xex")
 * and optional launch arguments string for platforms without execv (iOS companion-XEX switching).
 * Pass NULL or an empty target_module to clear.
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_set_pending_relaunch(const char* target_module,
                                                             const char* args);

/**
 * Consumes and clears the pending in-process title relaunch request.
 * Writes NUL-terminated strings into out_module (if non-null and cap > 0) and out_args
 * (if non-null and args_cap > 0).
 * Returns 1 if a pending relaunch was present and consumed, or 0 if none was pending.
 */
REX_IOS_HOST_SURFACE_C_API uint8_t rex_ios_take_pending_relaunch(char* out_module,
                                                                 size_t cap,
                                                                 char* out_args,
                                                                 size_t args_cap);

/**
 * Registers the active game dylib's rex::RegisterGame(rex::GameApi&) entrypoint in librexbase
 * before invoking rex_ios_run_title(), preserving RTLD_LOCAL isolation for already-compiled
 * game dylibs that do not call rex::SetGameRegistrar() themselves. Pass NULL to clear.
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_set_game_registrar(void* fn);

/**
 * Tells the engine whether the iOS host app is in the background (call with true from
 * willResignActive / didEnterBackground and false from didBecomeActive). iOS rejects Metal
 * command buffers committed while backgrounded, so GPU threads pause their commits until
 * this is cleared. Any thread. Defaults to false.
 */
REX_IOS_HOST_SURFACE_C_API void rex_ios_set_backgrounded(bool backgrounded);

/** Returns true while the host has marked the app as backgrounded. */
REX_IOS_HOST_SURFACE_C_API bool rex_ios_is_backgrounded(void);

/**
 * Blocks the calling GPU thread while the app is backgrounded. Returns at once when the app
 * is foreground, on rex_ios_set_backgrounded(false), or once rex_ios_request_shutdown() has
 * been called, so exit never deadlocks. Never call it from the main thread: the main thread
 * delivers the resume. Returns true if it waited.
 */
REX_IOS_HOST_SURFACE_C_API bool rex_ios_wait_while_backgrounded(void);

/**
 * Notifies the engine of a host memory-pressure warning (e.g. UIApplicationDidReceiveMemoryWarning
 * on iOS). Invokes registered trim handlers so GPU/host caches reclaim expendable memory.
 *
 * @param level Severity: 1 = warning (trim stale/idle caches), 2 = critical (aggressive trim).
 *              Values <= 0 are ignored and return 0.
 * @return Approximate number of bytes reclaimed immediately by synchronous handlers (deferred
 *         GPU-thread trims execute safely at the next frame boundary).
 */
REX_IOS_HOST_SURFACE_C_API size_t rex_ios_trim_memory(int level);

#ifdef __cplusplus
}
#endif

#endif  // REX_UI_IOS_HOST_SURFACE_C_H_
