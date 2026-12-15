// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        tests/unit/kernel/savepoint_c_test.cpp
 * @brief       The C entry points that save the running title
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <rex/kernel/savepoint_c.h>
#include "kernel/title_fixture.h"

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

#if defined(__APPLE__) && defined(__aarch64__) && !TARGET_OS_IPHONE
REX_TEST_CASE("savepoint C API is available while a title is loaded", "[kernel][savepoint]") {
  {
    rex::test::LoadedTitle title;
    CHECK(rex_savepoint_is_available() == 1);
  }
  CHECK(rex_savepoint_is_available() == 0);
}
#endif
