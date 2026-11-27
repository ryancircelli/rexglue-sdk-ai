/**
 * @file        tests/unit/base/thread_priority_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <thread>

#include <rex/platform/thread.h>
#include <rex/types.h>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

REX_TEST_CASE("SetCurrentThreadPriority accepts every ThreadPriority value", "[base][thread]") {
  constexpr std::array<rex::i32, 5> kPriorities = {
      rex::platform::ThreadPriority::kLowest,  rex::platform::ThreadPriority::kBelowNormal,
      rex::platform::ThreadPriority::kNormal,  rex::platform::ThreadPriority::kAboveNormal,
      rex::platform::ThreadPriority::kHighest,
  };
  bool finished = false;
  std::thread worker([&] {
    for (const rex::i32 priority : kPriorities) {
      rex::platform::SetCurrentThreadPriority(priority);
    }
    rex::platform::SetCurrentThreadPriority(rex::platform::ThreadPriority::kNormal);
    finished = true;
  });
  worker.join();
  CHECK(finished);
}

#if defined(__APPLE__)
REX_TEST_CASE("Priority changes keep the user-interactive QoS class on macOS", "[base][thread][qos]") {
  qos_class_t qos = QOS_CLASS_UNSPECIFIED;
  std::thread worker([&] {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    rex::platform::SetCurrentThreadPriority(rex::platform::ThreadPriority::kAboveNormal);
    pthread_get_qos_class_np(pthread_self(), &qos, nullptr);
  });
  worker.join();
  CHECK(qos == QOS_CLASS_USER_INTERACTIVE);
}
#endif
