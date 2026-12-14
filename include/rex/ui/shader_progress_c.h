// SPDX-License-Identifier: 0BSD
/**
 * @file        ui/shader_progress_c.h
 * @brief       Pure C ABI for live Metal shader compilation progress in rexbase.
 */

#ifndef REX_UI_SHADER_PROGRESS_C_H_
#define REX_UI_SHADER_PROGRESS_C_H_

#include <stdint.h>

#if defined(_WIN32)
#if defined(REX_BUILDING_BASE)
#define REX_SHADER_PROGRESS_C_API __declspec(dllexport)
#else
#define REX_SHADER_PROGRESS_C_API __declspec(dllimport)
#endif
#else
#define REX_SHADER_PROGRESS_C_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Snapshot of live Metal pipeline / shader seed compilation progress.
 */
typedef struct RexShaderCompileProgress {
  uint32_t pipelines_pending;
  uint32_t seed_queued;
  uint32_t seed_pending;
  uint32_t active;
} RexShaderCompileProgress;

/**
 * Reads the latest live shader compilation progress snapshot.
 */
REX_SHADER_PROGRESS_C_API void rex_shader_progress_get(RexShaderCompileProgress* out);

/**
 * Updates live shader compilation progress counters (lock-free).
 */
REX_SHADER_PROGRESS_C_API void rex_shader_progress_update(uint32_t pipelines_pending,
                                                          uint32_t seed_queued,
                                                          uint32_t seed_pending);

/**
 * Resets all shader compilation progress counters to zero.
 */
REX_SHADER_PROGRESS_C_API void rex_shader_progress_reset(void);

/**
 * Asks a running headless shader precompile (rex_metal_precompile_m360_shaders) to stop.
 * Process-wide flag; the precompile returns 1 with its progress saved.
 */
REX_SHADER_PROGRESS_C_API void rex_shader_precompile_cancel(void);

/** Returns 1 once rex_shader_precompile_cancel was called (until reset), else 0. */
REX_SHADER_PROGRESS_C_API int rex_shader_precompile_is_cancelled(void);

/** Clears the cancel flag (rex_metal_precompile_m360_shaders does this when it starts). */
REX_SHADER_PROGRESS_C_API void rex_shader_precompile_reset_cancel(void);

#if defined(_WIN32)
#define REX_METAL_PRECOMPILE_C_API
#else
#define REX_METAL_PRECOMPILE_C_API __attribute__((visibility("default")))
#endif

/**
 * Exported by librexgpu-xenos-metal (dlsym it): precompiles every Metal pipeline of a title's
 * shader seed into the persistent cache without booting the guest.
 *
 * The seed is meta/shader_seed/<TID>.{xsh,metal.xpso} of `m360_path` (with its sibling sidecar
 * .m360 overlays), else `fallback_seed_dir`/<TID>.{xsh,metal.xpso}. `cache_dir` is the cache root
 * the game uses (<support>/cache). `title_id` 0 reads the title id from the .m360 TOC.
 * Pipelines already stored by an earlier run are skipped; live progress goes through
 * rex_shader_progress_update (pipelines_pending, total, remaining). The binary archive is saved
 * about every 250 pipelines, at completion and on cancel. Runs are serialized process-wide; do
 * not run it while a game is running in the same process.
 *
 * Returns 0 when every pipeline is done, 1 when cancelled early (progress saved, a later run
 * resumes), and < 0 on error: -1 invalid arguments, -2 no title id, -3 no seed found,
 * -4 seed unreadable or for another pipeline description version, -5 no Metal device,
 * -6 shader translation or storage init failed.
 */
REX_METAL_PRECOMPILE_C_API int rex_metal_precompile_m360_shaders(const char* m360_path,
                                                                 const char* fallback_seed_dir,
                                                                 const char* cache_dir,
                                                                 uint32_t title_id);

#ifdef __cplusplus
}
#endif

#endif  // REX_UI_SHADER_PROGRESS_C_H_
