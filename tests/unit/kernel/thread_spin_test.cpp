// SPDX-License-Identifier: 0BSD
// Spin-wait detector state machine (no clocks, no sleeps).
#include "rex_test.h"

#include "base/app_harness.h"
#include "kernel/thread_spin.h"

#include <rex/kernel/mods.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/launch_request.h>
#include <rex/settings_registry.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <latch>
#include <thread>
#include <vector>

using rex::kernel::SpinTracker;

namespace {
SpinTracker::Config Cfg() {
  SpinTracker::Config c;
  c.gap_ns = 200000;
  c.threshold = 4;
  c.step_us = 10;
  c.max_sleep_us = 50;
  return c;
}
}  // namespace

REX_TEST_CASE("Back to back polls start sleeping after the threshold and grow to the cap",
              "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  rex::u64 now = 1000000;
  rex::u32 sleeps[10];
  for (int i = 0; i < 10; ++i) {
    sleeps[i] = t.OnPoll(now, c);
    now += 2000 + rex::u64{sleeps[i]} * 1000;  // 2 us of other work, plus our own sleep
    t.OnReturn(now);
  }
  CHECK(sleeps[0] == 0);
  CHECK(sleeps[3] == 0);
  CHECK(sleeps[4] == 10);
  CHECK(sleeps[5] == 20);
  CHECK(sleeps[8] == 50);
  CHECK(sleeps[9] == 50);
}

REX_TEST_CASE("A gap of other work ends the spin", "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  rex::u64 now = 1000000;
  for (int i = 0; i < 8; ++i) {
    t.OnPoll(now, c);
    now += 1000;
    t.OnReturn(now);
  }
  CHECK(t.run == 8);
  now += 500000;
  CHECK(t.OnPoll(now, c) == 0);
  CHECK(t.run == 1);
}

REX_TEST_CASE("Polls separated by real work never back off", "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  rex::u64 now = 1000000;
  for (int i = 0; i < 100; ++i) {
    CHECK(t.OnPoll(now, c) == 0);
    t.OnReturn(now);
    now += 300000;
  }
}

REX_TEST_CASE("The first poll and a clock that steps back are not spins", "[kernel][thread_spin]") {
  SpinTracker t;
  const auto c = Cfg();
  CHECK(t.OnPoll(5000, c) == 0);
  t.OnReturn(5000);
  CHECK(t.OnPoll(4000, c) == 0);
  CHECK(t.run == 1);
}

REX_TEST_CASE("A post between a guest retry and its park prevents sleeping", "[kernel][thread_spin]") {
  using namespace std::chrono;
  rex::kernel::PollPark park;
  const auto seen = park.generation();
  park.Kick();  // the producer posts before any waiter enters the OS
  REQUIRE(park.generation() != seen);
  const auto start = steady_clock::now();
  park.Park(500000, seen);
  CHECK(steady_clock::now() - start < milliseconds(100));
}

REX_TEST_CASE("One post releases every waiter using the previous generation", "[kernel][thread_spin]") {
  using namespace std::chrono;
  rex::kernel::PollPark park;
  const auto seen = park.generation();
  std::latch ready(2);
  auto wait = [&] {
    ready.count_down();
    park.Park(500000, seen);
  };
  std::thread first(wait);
  std::thread second(wait);
  ready.wait();
  std::this_thread::sleep_for(milliseconds(10));
  const auto start = steady_clock::now();
  park.Kick();
  first.join();
  second.join();
  CHECK(steady_clock::now() - start < milliseconds(250));
}

REX_TEST_CASE("rex_guest_acquire_fence resolves, links, and pairs with release",
              "[kernel][thread_spin]") {
  // Verify the built-in [[midasm_hook]] symbol resolves and links with C++ linkage.
  void (*hook)() = &rex_guest_acquire_fence;
  REQUIRE(hook != nullptr);

  std::atomic<int> payload{0};
  std::atomic<int> published{0};
  std::thread producer([&] {
    payload.store(42, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    published.store(1, std::memory_order_relaxed);
  });
  while (published.load(std::memory_order_relaxed) == 0) {
    std::this_thread::yield();
  }
  hook();
  CHECK(payload.load(std::memory_order_relaxed) == 42);
  producer.join();
}

REX_TEST_CASE("Deferred relaunch queue and runtime.relaunch command work",
              "[kernel][thread_spin][mods]") {
  // Drain any stale flag, verify rex_guest_check_relaunch is a safe no-op when unqueued.
  (void)rex::ConsumeRelaunch();
  void (*check_hook)() = &rex_guest_check_relaunch;
  REQUIRE(check_hook != nullptr);
  check_hook();
  CHECK_FALSE(rex::ConsumeRelaunch());

  rex::QueueRelaunch();
  CHECK(rex::ConsumeRelaunch());
  CHECK_FALSE(rex::ConsumeRelaunch());

  rex::test::RunInInit([] {
    rex::kernel::RuntimeSettings rs;
    const bool registered = static_cast<bool>(REX_SETTINGS().Register(rs));
    REQUIRE(REX_SETTINGS().Run("runtime.relaunch", ""));
    CHECK(rex::ConsumeRelaunch());
    if (registered) REX_SETTINGS().Unregister(rs);
  });
}

REX_TEST_CASE("TryReplaceGuestAsset inspects big-endian guest headers and dumps stock assets",
              "[kernel][thread_spin][mods]") {
  // Null/zero guards
  auto empty = rex::mods::TryReplaceGuestAsset(nullptr, 0);
  CHECK(empty.relative == nullptr);
  CHECK_FALSE(empty.replaced);

  // Synthetic guest memory buffer: header at 0x10, name at 0x40, payload at 0x80.
  std::vector<uint8_t> mem(256, 0);
  const char* rel = "scripts/test.gsc";
  std::memcpy(mem.data() + 0x40, rel, std::strlen(rel) + 1);
  const char payload[] = "GSC_DATA";
  std::memcpy(mem.data() + 0x80, payload, sizeof(payload) - 1);

  auto write_be32 = [&](uint32_t off, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(mem.data() + off, &v, 4);
  };
  write_be32(0x10, 0x40);                         // name_ptr
  write_be32(0x14, sizeof(payload) - 1);          // size
  write_be32(0x18, 0x80);                         // data_ptr

  const auto dump_dir =
      std::filesystem::temp_directory_path() / "rex_mod_asset_dump_unit_test";
  std::error_code ec;
  std::filesystem::remove_all(dump_dir, ec);
  setenv("REX_MOD_ASSET_DUMP", dump_dir.c_str(), 1);

  const auto info = rex::mods::TryReplaceGuestAsset(mem.data(), 0x10);
  unsetenv("REX_MOD_ASSET_DUMP");

  REQUIRE(info.relative != nullptr);
  CHECK(std::string_view(info.relative) == rel);
  CHECK(info.data_addr == 0x80);
  CHECK(info.size == sizeof(payload) - 1);
  CHECK_FALSE(info.replaced);

  const auto dumped = dump_dir / rel;
  REQUIRE(std::filesystem::exists(dumped));
  std::ifstream in(dumped, std::ios::binary);
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(content == "GSC_DATA");
  std::filesystem::remove_all(dump_dir, ec);
}
