// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Metal360 contributors. All rights reserved.

#ifndef REX_XAM_ACHIEVEMENT_CALLBACK_H_
#define REX_XAM_ACHIEVEMENT_CALLBACK_H_

#include <stdint.h>

#ifndef REX_XAM_API
#if defined(_WIN32)
#if defined(REX_BUILDING_XAM)
#define REX_XAM_API __declspec(dllexport)
#else
#define REX_XAM_API __declspec(dllimport)
#endif
#else
#define REX_XAM_API __attribute__((visibility("default")))
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Callback invoked when a title unlocks a previously locked achievement.
 *
 * String pointers are valid for the duration of the invocation and are always
 * non-null, null-terminated UTF-8 strings (empty string if unavailable).
 * The callback is invoked outside internal XAM locks; callers may safely
 * unregister or replace the callback from within the invocation.
 */
typedef void (*RexAchievementUnlockCallback)(
    uint32_t title_id,
    uint32_t achievement_id,
    uint32_t gamerscore,
    const char* name_utf8,
    const char* description_utf8,
    void* user_data);

/**
 * Registers or clears the process-wide achievement unlock callback exported by
 * librexxam.
 *
 * Passing cb == NULL (e.g. rex_set_achievement_callback(NULL, NULL)) clears
 * the registered callback and associated user_data. Thread-safe.
 */
REX_XAM_API void rex_set_achievement_callback(RexAchievementUnlockCallback cb,
                                              void* user_data);

/**
 * Renders the achievement chime: a two note crystalline bell, about 0.45 s, mono float samples in
 * [-1, 1] that start and end at silence. The launcher plays it when the unlock callback fires.
 *
 * Returns the number of samples written, at most `capacity`; 0 when out is NULL, sample_rate is not
 * 8000 to 192000, `capacity` is too small for the whole chime, or REX_AUDIO_MUTE / REX_APU_MUTE is
 * set. Call with out == NULL and capacity == 0 for no work; the length is about sample_rate * 0.45.
 */
REX_XAM_API uint32_t rex_achievement_chime_render(float* out, uint32_t capacity,
                                                  uint32_t sample_rate);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // REX_XAM_ACHIEVEMENT_CALLBACK_H_
