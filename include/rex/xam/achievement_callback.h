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

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // REX_XAM_ACHIEVEMENT_CALLBACK_H_
