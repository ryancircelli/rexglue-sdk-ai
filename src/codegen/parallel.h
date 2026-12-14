/**
 * @file        codegen/parallel.h
 * @brief       Bounded thread-pool helpers for deterministic parallel codegen
 *
 * @copyright   Copyright (c) 2026 ReXGlue Contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

#include <rex/platform/process.h>
#include <rex/types.h>

namespace rex::codegen {

/**
 * Resolves the worker thread count for parallel codegen phases.
 *
 * Precedence: explicit requested count (> 0), then REX_CODEGEN_JOBS environment variable (> 0),
 * then hardware concurrency (minimum 1).
 */
inline u32 ResolveCodegenJobs(u32 requested) {
  if (requested > 0) {
    return requested;
  }
  if (auto env = rex::platform::GetEnvironmentValue("REX_CODEGEN_JOBS"); env && !env->empty()) {
    u32 parsed = 0;
    const char* first = env->data();
    const char* last = first + env->size();
    auto [ptr, ec] = std::from_chars(first, last, parsed);
    if (ec == std::errc{} && ptr == last && parsed > 0) {
      return parsed;
    }
  }
  const u32 hw = std::thread::hardware_concurrency();
  return hw > 0 ? hw : 1u;
}

/**
 * Runs fn(begin, end) over [0, count) using up to jobs worker threads with dynamic chunking.
 *
 * Dynamic chunking avoids straggler stalls when work items have heavy-tailed sizes (such as
 * functions in large binaries) or heterogeneous CPU cores. Any exception thrown by a worker is
 * captured and rethrown on the calling thread after all workers join.
 */
template <typename Fn>
void ParallelForRange(size_t count, u32 jobs, Fn&& fn, size_t max_chunk = 32) {
  if (count == 0) {
    return;
  }
  const u32 resolved = ResolveCodegenJobs(jobs);
  const size_t worker_count = std::min<size_t>(resolved, count);
  if (worker_count <= 1) {
    fn(size_t{0}, count);
    return;
  }

  const size_t chunk_size =
      std::clamp(count / (worker_count * 16), size_t{1}, std::max<size_t>(1, max_chunk));

  std::atomic<size_t> cursor{0};
  std::mutex error_mutex;
  std::exception_ptr first_error;

  auto worker = [&]() {
    try {
      while (true) {
        const size_t begin = cursor.fetch_add(chunk_size, std::memory_order_relaxed);
        if (begin >= count) {
          break;
        }
        const size_t end = std::min(begin + chunk_size, count);
        fn(begin, end);
      }
    } catch (...) {
      std::lock_guard lock(error_mutex);
      if (!first_error) {
        first_error = std::current_exception();
      }
      cursor.store(count, std::memory_order_relaxed);
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(worker_count - 1);
  for (size_t i = 1; i < worker_count; ++i) {
    threads.emplace_back(worker);
  }
  worker();
  for (auto& t : threads) {
    t.join();
  }
  if (first_error) {
    std::rethrow_exception(first_error);
  }
}

/** Convenience wrapper invoking fn(index) for each index in [0, count). */
template <typename Fn>
void ParallelFor(size_t count, u32 jobs, Fn&& fn, size_t max_chunk = 32) {
  ParallelForRange(
      count, jobs,
      [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
          fn(i);
        }
      },
      max_chunk);
}

}  // namespace rex::codegen
