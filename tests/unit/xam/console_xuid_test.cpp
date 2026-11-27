// SPDX-License-Identifier: 0BSD
// Per-console XUIDs: the game sees one made from console_id.txt, saves stay under the old XUID.
#include "rex_test.h"

#include <filesystem>
#include <fstream>

#include <rex/xam/user_profile.h>

TEST_CASE("Console id gives each player its own XUID and keeps the save folder", "[xam][xuid]") {
  const auto root = std::filesystem::temp_directory_path() / "rex-console-xuid-test";
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);
  std::ofstream(root / "console_id.txt") << "762184EADE\n";
  const auto id = rex::xam::UserProfile::LoadConsoleId(root);
  CHECK(id == 0x762184EADEull);
  rex::xam::UserProfile::SetConsoleId(id);
  rex::xam::UserProfile player(0, "User", true);
  CHECK(player.GetXUID() == 0xB13E762184EADE00ull);
  CHECK(rex::xam::UserProfile::StorageXuid(player.GetXUID()) == 0xB13EBABEBABEBABEull);
  CHECK(rex::xam::UserProfile::StorageXuid(0x1234) == 0x1234);
  std::filesystem::remove(root / "console_id.txt");
  const auto made = rex::xam::UserProfile::LoadConsoleId(root);
  CHECK(made != 0);
  CHECK(rex::xam::UserProfile::LoadConsoleId(root) == made);
  rex::xam::UserProfile::SetConsoleId(0);
  CHECK(rex::xam::UserProfile(1, "P2", true).GetXUID() == 0xB13EBABEBABEBABFull);
  std::filesystem::remove_all(root);
}
