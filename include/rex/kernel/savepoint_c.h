/* SPDX-License-Identifier: BSD-3-Clause */
/**
 * @file        kernel/savepoint_c.h
 * @brief       Plain C entry points for a host app to save the running title to a file
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#ifndef REX_KERNEL_SAVEPOINT_C_H_
#define REX_KERNEL_SAVEPOINT_C_H_

#include <stddef.h>

#if defined(_WIN32)
#define REX_SAVEPOINT_C_API __declspec(dllexport)
#else
#define REX_SAVEPOINT_C_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 1 if a title is running and this build can save it, else 0. */
REX_SAVEPOINT_C_API int rex_savepoint_is_available(void);

/*
 * Saves the running title to `path_utf8` (a save point file this build can load at launch).
 * Safe from any host thread; returns at once when no title is running.
 * Returns 0 on success, -1 invalid args, -2 no running title, -3 already capturing,
 * -4 capture failed, -5 the app is backgrounded. When err_buf is not NULL and err_cap > 0,
 * a failure writes a null-terminated message into it.
 *
 * iOS: the capture commits Metal work, so it returns -5 at once while rex_ios_is_backgrounded().
 * To save on the way to the background, call it first and then rex_ios_set_backgrounded(true),
 * on the same thread (the main thread, in willResignActive or didEnterBackground).
 */
REX_SAVEPOINT_C_API int rex_savepoint_capture(const char* path_utf8, char* err_buf, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* REX_KERNEL_SAVEPOINT_C_H_ */
