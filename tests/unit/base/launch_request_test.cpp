// SPDX-License-Identifier: 0BSD
// XamLoaderLaunchTitle hand-over: the request store and the file the next executable reads.
#include "rex_test.h"

#include <filesystem>

#include <rex/launch_request.h>

TEST_CASE("Launch request is taken once", "[base][launch]") {
  rex::RequestLaunch({"game:\\default_mp.xex", 2, true, {1, 2, 3}});
  auto taken = rex::TakeLaunchRequest();
  REQUIRE(taken);
  CHECK(taken->path == "game:\\default_mp.xex");
  CHECK_FALSE(rex::TakeLaunchRequest());
}

TEST_CASE("Hand-over file round-trips path, flags and launch data", "[base][launch]") {
  const auto file = std::filesystem::temp_directory_path() / "rex-launch-request-test.bin";
  const rex::LaunchRequest sent{"game:\\default_mp.xex", 0x10, true, std::vector<rex::u8>(992, 0x5A)};
  REQUIRE(rex::WriteLaunchFile(file, sent));
  auto got = rex::ReadLaunchFile(file);
  std::filesystem::remove(file);
  REQUIRE(got);
  CHECK(got->path == sent.path);
  CHECK(got->flags == sent.flags);
  CHECK(got->data_present);
  CHECK(got->data == sent.data);
  CHECK_FALSE(rex::ReadLaunchFile(file));
}
