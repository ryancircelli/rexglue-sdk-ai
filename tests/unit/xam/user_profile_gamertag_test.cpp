// SPDX-License-Identifier: 0BSD
// Custom player 1 gamertag and the names of players 2 to 4 that follow it.
#include "rex_test.h"

#include <cstdlib>

#include <rex/xam/user_profile.h>

using rex::xam::UserProfile;

namespace {
struct EnvGamertag {
  explicit EnvGamertag(const char* value) {
    if (value) {
      setenv("REX_USER_GAMERTAG", value, 1);
    } else {
      unsetenv("REX_USER_GAMERTAG");
    }
  }
  ~EnvGamertag() { unsetenv("REX_USER_GAMERTAG"); }
};
}  // namespace

REX_TEST_CASE("Player 1 uses the custom gamertag", "[xam][user_profile][gamertag]") {
  EnvGamertag env(nullptr);
  CHECK(UserProfile::PlayerName(0, "Ryan") == "Ryan");
  CHECK(UserProfile::PlayerName(0, "  Ryan  ") == "Ryan");
}

REX_TEST_CASE("The environment sets the gamertag when the setting is empty",
              "[xam][user_profile][gamertag]") {
  EnvGamertag env("EnvTag");
  CHECK(UserProfile::PlayerName(0, "") == "EnvTag");
  CHECK(UserProfile::PlayerName(0, "SettingTag") == "SettingTag");
}

REX_TEST_CASE("Gamertags are cut to 15 characters", "[xam][user_profile][gamertag]") {
  EnvGamertag env(nullptr);
  CHECK(UserProfile::PlayerName(0, "ABCDEFGHIJKLMNOPQRST") == "ABCDEFGHIJKLMNO");
  // A cut ending in a space does not leave the space behind.
  CHECK(UserProfile::PlayerName(0, "ABCDEFGHIJKLMN  OPQ") == "ABCDEFGHIJKLMN");
}

REX_TEST_CASE("Empty, blank or unprintable gamertags fall back to User",
              "[xam][user_profile][gamertag]") {
  EnvGamertag env(nullptr);
  CHECK(UserProfile::PlayerName(0, "") == "User");
  CHECK(UserProfile::PlayerName(0, " \t ") == "User");
  CHECK(UserProfile::PlayerName(0, "\x01\x02") == "User");
}

REX_TEST_CASE("Players 2 to 4 keep Player N without a custom gamertag",
              "[xam][user_profile][gamertag]") {
  EnvGamertag env(nullptr);
  CHECK(UserProfile::PlayerName(1, "", "Player 2") == "Player 2");
  CHECK(UserProfile::PlayerName(2, "", "") == "Player 3");
  CHECK(UserProfile::PlayerName(3, "", "Player 4") == "Player 4");
}

REX_TEST_CASE("Players 2 to 4 follow a custom gamertag within 15 characters",
              "[xam][user_profile][gamertag]") {
  EnvGamertag env(nullptr);
  CHECK(UserProfile::PlayerName(1, "Ryan", "Player 2") == "Ryan (2)");
  CHECK(UserProfile::PlayerName(2, "Ryan", "") == "Ryan (3)");
  CHECK(UserProfile::PlayerName(3, "ABCDEFGHIJKLMNOPQRST", "Player 4") == "ABCDEFGHIJK (4)");
  CHECK(UserProfile::PlayerName(3, "ABCDEFGHIJKLMNOPQRST", "Player 4").size() == 15);
}

REX_TEST_CASE("A renamed slot keeps its own name", "[xam][user_profile][gamertag]") {
  EnvGamertag env(nullptr);
  CHECK(UserProfile::PlayerName(1, "Ryan", "Bella") == "Bella");
}
