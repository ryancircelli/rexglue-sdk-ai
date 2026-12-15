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

namespace {

Fiber* g_chain_fibers[4] = {};
int g_chain_trace[8] = {};
int g_chain_idx = 0;

void ChainFiberEntry(void* raw_idx) {
  const int id = static_cast<int>(reinterpret_cast<uintptr_t>(raw_idx));
  // Keep several callee-saved integer and floating-point values live across switches.
  volatile rex::u64 i0 = 0x1000000000000001ull + static_cast<rex::u64>(id);
  volatile rex::u64 i1 = 0x2000000000000002ull + static_cast<rex::u64>(id);
  volatile rex::u64 i2 = 0x3000000000000003ull + static_cast<rex::u64>(id);
  volatile rex::u64 i3 = 0x4000000000000004ull + static_cast<rex::u64>(id);
  volatile double d0 = 1.25 + id;
  volatile double d1 = 2.50 + id;
  volatile double d2 = 3.75 + id;
  volatile double d3 = 4.125 + id;

  // Bind copies in non-volatile locals to exercise register preservation across SwitchTo.
  const rex::u64 a0 = i0, a1 = i1, a2 = i2, a3 = i3;
  const rex::u64 a4 = a0 ^ 0x55AA55AA55AA55AAull;
  const rex::u64 a5 = a1 ^ 0xAA55AA55AA55AA55ull;
  const rex::u64 a6 = a2 + a3;
  const rex::u64 a7 = a4 + a5;
  const double f0 = d0, f1 = d1, f2 = d2, f3 = d3;
  const double f4 = f0 * 3.0, f5 = f1 * 5.0, f6 = f2 * 7.0, f7 = f3 * 11.0;

  for (int round = 0; round < 2; ++round) {
    g_chain_trace[g_chain_idx++] = id;
    Fiber::SwitchTo(g_chain_fibers[(id + 1) % 4]);
    // Verify all callee-saved values survived untouched.
    const bool ok = (a0 == i0) && (a1 == i1) && (a2 == i2) && (a3 == i3) &&
                    (a4 == (i0 ^ 0x55AA55AA55AA55AAull)) &&
                    (a5 == (i1 ^ 0xAA55AA55AA55AA55ull)) && (a6 == i2 + i3) &&
                    (a7 == a4 + a5) && (f0 == d0) && (f1 == d1) && (f2 == d2) && (f3 == d3) &&
                    (f4 == d0 * 3.0) && (f5 == d1 * 5.0) && (f6 == d2 * 7.0) && (f7 == d3 * 11.0);
    if (!ok) {
      g_chain_trace[0] = -999;
    }
  }
  Fiber::SwitchTo(g_chain_fibers[0]);
}

}  // namespace

REX_TEST_CASE("rex::platform::Fiber preserves callee-saved registers across multi-fiber chain and self-switch",
              "[base][fiber]") {
  g_chain_idx = 0;
  for (int& v : g_chain_trace) v = 0;

  g_chain_fibers[0] = Fiber::ConvertCurrentThread();
  REQUIRE(g_chain_fibers[0] != nullptr);
  REQUIRE(Fiber::GetCurrent() == g_chain_fibers[0]);

  // Self-switch must be a safe no-op.
  Fiber::SwitchTo(g_chain_fibers[0]);
  REQUIRE(Fiber::GetCurrent() == g_chain_fibers[0]);

  for (int i = 1; i <= 3; ++i) {
    g_chain_fibers[i] = Fiber::Create(size_t{256} * 1024, ChainFiberEntry,
                                      reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
    REQUIRE(g_chain_fibers[i] != nullptr);
  }

  // Round 1: main(0) -> 1 -> 2 -> 3 -> main(0)
  Fiber::SwitchTo(g_chain_fibers[1]);
  REQUIRE(Fiber::GetCurrent() == g_chain_fibers[0]);
  // Round 2: main(0) -> 1 -> 2 -> 3 -> main(0)
  Fiber::SwitchTo(g_chain_fibers[1]);
  REQUIRE(Fiber::GetCurrent() == g_chain_fibers[0]);

  CHECK(g_chain_idx == 6);
  CHECK(g_chain_trace[0] == 1);
  CHECK(g_chain_trace[1] == 2);
  CHECK(g_chain_trace[2] == 3);
  CHECK(g_chain_trace[3] == 1);
  CHECK(g_chain_trace[4] == 2);
  CHECK(g_chain_trace[5] == 3);

  for (int i = 1; i <= 3; ++i) {
    g_chain_fibers[i]->Destroy();
    g_chain_fibers[i] = nullptr;
  }
  g_chain_fibers[0]->Destroy();
  g_chain_fibers[0] = nullptr;
  CHECK(Fiber::GetCurrent() == nullptr);
}
