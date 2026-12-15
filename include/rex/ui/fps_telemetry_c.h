// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        ui/fps_telemetry_c.h
 * @brief       Pure C ABI for live game / display FPS and frame generation state in rexbase.
 */

#ifndef REX_UI_FPS_TELEMETRY_C_H_
#define REX_UI_FPS_TELEMETRY_C_H_

#include <stdint.h>

#if defined(_WIN32)
#if defined(REX_BUILDING_BASE)
#define REX_FPS_TELEMETRY_C_API __declspec(dllexport)
#else
#define REX_FPS_TELEMETRY_C_API __declspec(dllimport)
#endif
#else
#define REX_FPS_TELEMETRY_C_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RexFpsTelemetry {
  float game_fps;            /* guest rendered FPS (e.g. 30 or 60) */
  float display_fps;         /* presented FPS (e.g. 60 when 2x frame generation is on) */
  float frame_time_ms;       /* smoothed frame time */
  uint8_t frame_gen_active;  /* 1 while GPU frame generation is interpolating */
  uint8_t upscale_active;    /* 1 while spatial upscaling is on */
  uint8_t reserved[2];
  uint64_t frame_count;
} RexFpsTelemetry;

/** Publishes the latest snapshot. Single writer (the presenter); NULL is ignored. */
REX_FPS_TELEMETRY_C_API void rex_runtime_report_fps(const RexFpsTelemetry* telemetry);

/** Copies the latest snapshot; always a consistent one, never torn. NULL is ignored. */
REX_FPS_TELEMETRY_C_API void rex_runtime_get_fps(RexFpsTelemetry* out_telemetry);

/** Zeroes the snapshot, for a game switch. */
REX_FPS_TELEMETRY_C_API void rex_runtime_reset_fps(void);

#ifdef __cplusplus
}
#endif

#endif  // REX_UI_FPS_TELEMETRY_C_H_
