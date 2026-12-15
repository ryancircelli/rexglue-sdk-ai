// SPDX-License-Identifier: 0BSD
/**
 * @file        memory_trim.h
 * @brief       Thread-safe callback registry for host memory-pressure trim notifications.
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include <rex/platform.h>

namespace rex {

using MemoryTrimHandle = uint64_t;
using MemoryTrimCallback = size_t (*)(int level, void* context);

/**
 * Registers a callback invoked when the host signals memory pressure via rex_ios_trim_memory().
 *
 * @param callback Function returning approximate bytes reclaimed synchronously. Null returns 0.
 * @param context  Opaque pointer passed back to @p callback.
 * @return Non-zero handle to pass to UnregisterMemoryTrimCallback() before destroying @p context.
 */
REX_BASE_API MemoryTrimHandle RegisterMemoryTrimCallback(MemoryTrimCallback callback,
                                                         void* context);

/**
 * Unregisters a previously registered memory-trim callback.
 *
 * If the callback is currently executing on another thread, this waits until that invocation
 * completes so the caller may safely destroy its context immediately afterward. Re-entrant calls
 * from inside the callback itself unregister immediately without waiting.
 */
REX_BASE_API void UnregisterMemoryTrimCallback(MemoryTrimHandle handle);

}  // namespace rex
