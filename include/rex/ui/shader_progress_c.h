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

#ifdef __cplusplus
}
#endif

#endif  // REX_UI_SHADER_PROGRESS_C_H_
