/**
 * @file        tests/unit/base/fiber_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include <rex/platform/thread.h>

#include <thread>

using rex::platform::Fiber;

// Fiber entry functions cannot capture closures, so these are globals.
static Fiber* g_main = nullptr;
static int g_count = 0;

static void CountingFiber(void*) {
  ++g_count;
  Fiber::SwitchTo(g_main);
  ++g_count;
  Fiber::SwitchTo(g_main);
}

REX_TEST_CASE("rex::platform::Fiber switches context", "[base][fiber]") {
  g_count = 0;
  g_main = Fiber::ConvertCurrentThread();
  auto* f = Fiber::Create(size_t{256} * 1024, CountingFiber, nullptr);

  REQUIRE(g_count == 0);
  Fiber::SwitchTo(f);
  REQUIRE(g_count == 1);
  Fiber::SwitchTo(f);
  REQUIRE(g_count == 2);

  f->Destroy();
  g_main->Destroy();
  g_main = nullptr;
}

#if !defined(_WIN32)
static volatile rex::u8 g_deep_sum = 0;

static void DeepStackFiber(void* done) {
  volatile rex::u8 big[4 * 1024 * 1024];  // more than the old 256 KB fiber stack
  for (size_t i = 0; i < sizeof(big); i += 4096) big[i] = static_cast<rex::u8>(i >> 12);
  g_deep_sum = big[sizeof(big) - 4096];
  *static_cast<bool*>(done) = true;
  Fiber::SwitchTo(g_main);
}

REX_TEST_CASE("rex::platform::Fiber runs code that needs megabytes of host stack", "[base][fiber]") {
  bool done = false;
  std::thread([&] {
    g_main = Fiber::ConvertCurrentThread();
    auto* f = Fiber::Create(size_t{16} * 1024 * 1024, DeepStackFiber, &done);
    if (f) {
      Fiber::SwitchTo(f);
      f->Destroy();
    }
    g_main->Destroy();
    g_main = nullptr;
  }).join();
  CHECK(done);
}
#endif
