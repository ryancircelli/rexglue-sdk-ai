// SPDX-License-Identifier: 0BSD

#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/memory_trim.h>
#include <rex/ui/ios_host_surface_c.h>

namespace {

struct TrimProbe {
  std::vector<int> levels;
  size_t warning_bytes = 0;
  size_t critical_bytes = 0;
};

size_t ProbeCallback(int level, void* context) {
  auto* probe = static_cast<TrimProbe*>(context);
  probe->levels.push_back(level);
  return level >= 2 ? probe->critical_bytes : probe->warning_bytes;
}

struct ReentrantContext {
  rex::MemoryTrimHandle handle = 0;
  int calls = 0;
};

size_t ReentrantUnregisterCallback(int /*level*/, void* context) {
  auto* ctx = static_cast<ReentrantContext*>(context);
  ++ctx->calls;
  rex::UnregisterMemoryTrimCallback(ctx->handle);
  return 4096;
}

struct BlockingContext {
  std::promise<void> entered;
  std::atomic<bool> release{false};
  std::atomic<bool> finished{false};
};

size_t BlockingCallback(int /*level*/, void* context) {
  auto* ctx = static_cast<BlockingContext*>(context);
  ctx->entered.set_value();
  while (!ctx->release.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ctx->finished.store(true, std::memory_order_release);
  return 8192;
}

}  // namespace

TEST_CASE("rex_ios_trim_memory invokes registered handlers and sums reclaimed bytes",
          "[base][memory_trim]") {
  TrimProbe a{{}, 1024, 4096};
  TrimProbe b{{}, 2048, 8192};

  const rex::MemoryTrimHandle ha = rex::RegisterMemoryTrimCallback(&ProbeCallback, &a);
  const rex::MemoryTrimHandle hb = rex::RegisterMemoryTrimCallback(&ProbeCallback, &b);
  REQUIRE(ha != 0);
  REQUIRE(hb != 0);
  REQUIRE(ha != hb);

  // Non-positive levels are ignored.
  CHECK(rex_ios_trim_memory(0) == 0);
  CHECK(rex_ios_trim_memory(-1) == 0);
  CHECK(a.levels.empty());
  CHECK(b.levels.empty());

  // Warning (level 1).
  CHECK(rex_ios_trim_memory(1) == 1024 + 2048);
  REQUIRE(a.levels.size() == 1);
  REQUIRE(b.levels.size() == 1);
  CHECK(a.levels[0] == 1);
  CHECK(b.levels[0] == 1);

  // Critical (level 2).
  CHECK(rex_ios_trim_memory(2) == 4096 + 8192);
  REQUIRE(a.levels.size() == 2);
  REQUIRE(b.levels.size() == 2);
  CHECK(a.levels[1] == 2);
  CHECK(b.levels[1] == 2);

  // Unregistering one handler removes only that handler.
  rex::UnregisterMemoryTrimCallback(ha);
  CHECK(rex_ios_trim_memory(1) == 2048);
  CHECK(a.levels.size() == 2);
  CHECK(b.levels.size() == 3);

  // Safe no-ops for already-unregistered and zero handles.
  rex::UnregisterMemoryTrimCallback(ha);
  rex::UnregisterMemoryTrimCallback(0);
  rex::UnregisterMemoryTrimCallback(hb);
  CHECK(rex_ios_trim_memory(2) == 0);
  CHECK(b.levels.size() == 3);
}

TEST_CASE("rex_ios_trim_memory handles null registration, overflow saturation, and self-unregister",
          "[base][memory_trim]") {
  CHECK(rex::RegisterMemoryTrimCallback(nullptr, nullptr) == 0);

  TrimProbe huge1{{}, std::numeric_limits<size_t>::max() - 10, 0};
  TrimProbe huge2{{}, 100, 0};
  const rex::MemoryTrimHandle h1 = rex::RegisterMemoryTrimCallback(&ProbeCallback, &huge1);
  const rex::MemoryTrimHandle h2 = rex::RegisterMemoryTrimCallback(&ProbeCallback, &huge2);
  CHECK(rex_ios_trim_memory(1) == std::numeric_limits<size_t>::max());
  rex::UnregisterMemoryTrimCallback(h1);
  rex::UnregisterMemoryTrimCallback(h2);

  ReentrantContext reentrant{};
  reentrant.handle = rex::RegisterMemoryTrimCallback(&ReentrantUnregisterCallback, &reentrant);
  REQUIRE(reentrant.handle != 0);
  CHECK(rex_ios_trim_memory(1) == 4096);
  CHECK(reentrant.calls == 1);
  CHECK(rex_ios_trim_memory(1) == 0);
  CHECK(reentrant.calls == 1);
}

TEST_CASE("UnregisterMemoryTrimCallback waits for an in-flight callback on another thread",
          "[base][memory_trim]") {
  BlockingContext ctx{};
  auto entered_future = ctx.entered.get_future();
  const rex::MemoryTrimHandle handle = rex::RegisterMemoryTrimCallback(&BlockingCallback, &ctx);
  REQUIRE(handle != 0);

  std::atomic<size_t> trimmed_bytes{0};
  std::thread trimmer([&] { trimmed_bytes.store(rex_ios_trim_memory(2), std::memory_order_release); });

  REQUIRE(entered_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

  std::atomic<bool> unregister_returned{false};
  std::thread unregistrar([&] {
    rex::UnregisterMemoryTrimCallback(handle);
    unregister_returned.store(true, std::memory_order_release);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  CHECK(!unregister_returned.load(std::memory_order_acquire));

  ctx.release.store(true, std::memory_order_release);
  unregistrar.join();
  CHECK(ctx.finished.load(std::memory_order_acquire));

  trimmer.join();
  CHECK(trimmed_bytes.load(std::memory_order_acquire) == 8192);
}
