// SPDX-License-Identifier: 0BSD
// rex::CurrentLogFile reports the file the logger writes to.
#include "rex_test.h"

#include <filesystem>
#include <thread>

#include <rex/logging/logger.h>

#include "base/app_harness.h"

REX_TEST_CASE("CurrentLogFile follows the logging lifecycle", "[base][logging]") {
  std::filesystem::path current;
  std::filesystem::path from_thread;
  rex::test::RunInInit([&] {
    current = rex::CurrentLogFile();
    // Any thread may read it.
    std::thread reader([&] { from_thread = rex::CurrentLogFile(); });
    reader.join();
    CHECK(std::filesystem::exists(current));
  });
  CHECK(current.is_absolute());
  CHECK(current.extension() == ".log");
  CHECK(from_thread == current);
  CHECK(rex::CurrentLogFile().empty());
}
