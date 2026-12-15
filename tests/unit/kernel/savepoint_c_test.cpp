// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        tests/unit/kernel/savepoint_c_test.cpp
 * @brief       The C entry points that save the running title
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <string>
#include <thread>

#include <rex/kernel/savepoint.h>
#include <rex/kernel/savepoint_c.h>
#include <rex/ui/ios_host_surface_c.h>
#include "kernel/title_fixture.h"
#include "temp_folder.h"

REX_TEST_CASE("savepoint C API refuses bad arguments and a missing title", "[kernel][savepoint]") {
  CHECK(rex_savepoint_is_available() == 0);
  char err[64];
  std::memset(err, 'x', sizeof err);
  CHECK(rex_savepoint_capture(nullptr, err, sizeof err) == -1);
  CHECK(std::strlen(err) > 0);
  CHECK(rex_savepoint_capture("", nullptr, 0) == -1);
  std::memset(err, 'x', sizeof err);
  CHECK(rex_savepoint_capture("/tmp/none.rexsp", err, sizeof err) == -2);
  CHECK(std::strcmp(err, "no title is running") == 0);
  char tiny[4];
  CHECK(rex_savepoint_capture("/tmp/none.rexsp", tiny, sizeof tiny) == -2);
  CHECK(std::strlen(tiny) == 3);  // truncated, still terminated
}

#if defined(__APPLE__) && defined(__aarch64__)  // macOS and iOS
REX_TEST_CASE("savepoint C API is available while a title is loaded", "[kernel][savepoint]") {
  {
    rex::test::LoadedTitle title;
    CHECK(rex_savepoint_is_available() == 1);
  }
  CHECK(rex_savepoint_is_available() == 0);
}

namespace {

using namespace std::chrono_literals;

/** Stands in for the Metal command processor: calls the safe point and accepts the GPU state. */
struct FakeCommandProcessor {
  FakeCommandProcessor() {
    rex::kernel::savepoint::SetGraphicsHook(this, [](void*, int, std::vector<rex::u8>& state,
                                                     std::vector<rex::u8>& pages) {
      state.clear();
      pages.clear();
      return true;
    });
    thread = std::jthread([](std::stop_token stop) {
      for (rex::u32 frame = 1; !stop.stop_requested(); ++frame) {
        rex::kernel::savepoint::AtSafePoint(frame);
        std::this_thread::sleep_for(1ms);
      }
    });
  }
  ~FakeCommandProcessor() {
    thread = {};
    rex::kernel::savepoint::SetGraphicsHook(nullptr, nullptr);
  }
  std::jthread thread;
};

}  // namespace

REX_TEST_CASE("savepoint C API captures a file that a fresh launch loads",
              "[kernel][savepoint]") {
  rex::test::TempFolder folder("rex_savepoint_c_roundtrip_");
  const std::string path = (folder.path / "quick.sp").string();
  {
    rex::test::LoadedTitle title;
    FakeCommandProcessor cp;
    char err[256] = {};
    const int rc = rex_savepoint_capture(path.c_str(), err, sizeof err);
    INFO(err);
    REQUIRE(rc == 0);
    CHECK(std::filesystem::file_size(path) > 0);
  }
  // Quick Resume: the next launch is handed the file (REX_LOAD_SAVEPOINT) before the title starts.
  rex::test::LoadedTitle title;
  FakeCommandProcessor cp;
  CHECK(rex::kernel::savepoint::Check(path).empty());
  CHECK(rex::kernel::savepoint::LoadAtLaunch(path));
}

REX_TEST_CASE("savepoint capture while backgrounded returns at once with the GPU parked",
              "[kernel][savepoint]") {
  rex::test::LoadedTitle title;
  FakeCommandProcessor cp;
  rex::test::TempFolder folder("rex_savepoint_c_background_");
  const std::string path = (folder.path / "quick.sp").string();
  rex_ios_set_backgrounded(true);
  // The Metal command processor parks before a commit; the capture must not wait for it.
  auto gpu = std::async(std::launch::async, [] { return rex_ios_wait_while_backgrounded(); });
  char err[256] = {};
  const auto start = std::chrono::steady_clock::now();
  CHECK(rex_savepoint_capture(path.c_str(), err, sizeof err) == -5);
  CHECK(std::string(err).find("background") != std::string::npos);
  // A request that reaches the safe point anyway (Control, the overlay's path) is refused there.
  const std::string reply = rex::kernel::savepoint::Control("file " + path, 30000);
  CHECK(reply.starts_with("error the app is in the background"));
  CHECK(std::chrono::steady_clock::now() - start < 5s);
  CHECK_FALSE(std::filesystem::exists(path));
  CHECK(gpu.wait_for(0ms) == std::future_status::timeout);  // still parked: nothing resumed it
  rex_ios_set_backgrounded(false);
  CHECK(gpu.get());
  // Back in the foreground the same capture goes through.
  CHECK(rex_savepoint_capture(path.c_str(), err, sizeof err) == 0);
}
#endif
