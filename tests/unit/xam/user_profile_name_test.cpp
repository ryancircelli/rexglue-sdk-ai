// SPDX-License-Identifier: 0BSD
// Gamertags of the local offline profiles: printable ASCII, at most 15 characters.
#include "rex_test.h"

#include <atomic>
#include <cstdlib>
#include <thread>

#include <rex/kernel/types/status.h>
#include <rex/xam/user_profile.h>

#include "kernel/kernel_fixture.h"
#include "xam/live_broker.h"
#include "xam/xam_state.h"

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::xam::UserProfile;

REX_TEST_CASE("Short printable names are kept", "[xam][user_profile]") {
  CHECK(UserProfile::SanitizeName("Player 3") == "Player 3");
}

REX_TEST_CASE("Names are truncated to 15 characters", "[xam][user_profile]") {
  CHECK(UserProfile::SanitizeName("ABCDEFGHIJKLMNOPQRST") == "ABCDEFGHIJKLMNO");
}

REX_TEST_CASE("Non-printable characters are dropped", "[xam][user_profile]") {
  CHECK(UserProfile::SanitizeName("Bob\t\x01\n") == "Bob");
  CHECK(UserProfile::SanitizeName("Zo\xC3\xAB") == "Zo");
}

REX_TEST_CASE("Copies of a game on one machine have different player XUIDs", "[xam][user_profile]") {
  setenv("REX_INSTANCE", "3", 1);
  UserProfile copy3(1, "Player 2", true);
  setenv("REX_INSTANCE", "0", 1);
  UserProfile copy0(1, "Player 2", true);
  unsetenv("REX_INSTANCE");
  CHECK(copy3.GetXUID() == 0xB13EBABEBABEBDBFull);
  CHECK(copy0.GetXUID() == 0xB13EBABEBABEBABFull);
  CHECK((copy3.GetXUID() & 0x00C0000000000000ull) == 0);
}

REX_TEST_CASE("Each local profile has its own stable XUID and sign-in state",
              "[xam][user_profile]") {
  UserProfile first(0, "User", true);
  UserProfile second(1, "Player 2", false);
  CHECK(first.GetXUID() == 0xB13EBABEBABEBABEull);
  CHECK(second.GetXUID() == 0xB13EBABEBABEBABFull);
  CHECK(first.GetSigninState() == 1);
  CHECK(second.GetSigninState() == 0);
  CHECK(second.GetName() == "Player 2");
  CHECK(second.GetUserIndex() == 1);
}

REX_TEST_CASE("By default only player 1 is signed in and the others answer no user",
              "[xam][user_profile]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto& xam = rex::xam::CurrentXAM();
    CHECK(xam.GetSignedInUserMask() == 1);
    REQUIRE(xam.GetUserProfile(1) != nullptr);
    CHECK(xam.GetUserProfile(1)->GetName() == "Player 2");
    CHECK(xam.GetUserProfile(4) == nullptr);
    CHECK(c.XAM("XamUserGetSigninState", {0}) == 1);
    CHECK(c.XAM("XamUserGetSigninState", {1}) == 0);
    const u32 xuid = c.Alloc(8);
    CHECK(c.XAM("XamUserGetXUID", {1, 1, xuid}) == rex::kernel::X_E_NO_SUCH_USER);
    CHECK(c.XAM("XamUserGetXUID", {0, 1, xuid}) == rex::kernel::X_E_SUCCESS);
  });
}

REX_TEST_CASE("Queries for a player who is not signed in fail", "[xam][user_profile]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 out = c.Alloc(4);
    CHECK(c.XAM("XamUserCheckPrivilege", {1, 254, out}) == rex::kernel::X_ERROR_NO_SUCH_USER);
    CHECK(c.XAM("XamUserContentRestrictionGetFlags", {1, out}) ==
          rex::kernel::X_ERROR_NO_SUCH_USER);
    CHECK(c.XAM("XamUserGetAgeGroup", {1, out, 0}) == rex::kernel::X_ERROR_NO_SUCH_USER);
    CHECK(c.XAM("XamUserAreUsersFriends", {1, 0, 0, out, 0}) ==
          rex::kernel::X_ERROR_NOT_LOGGED_ON);
    CHECK(c.XAM("XamUserIsOnlineEnabled", {0}) == 1);
    CHECK(c.XAM("XamUserIsOnlineEnabled", {1}) == 0);
    CHECK(c.XAM("XamUserGetMembershipTierFromXUID", {0xB13EBABEBABEBABFull}) == 0);
    const u32 index = c.Alloc(4);
    CHECK(c.XAM("XamUserGetIndexFromXUID", {0xB13EBABEBABEBABFull, 0, index}) ==
          rex::kernel::X_E_NO_SUCH_USER);
  });
}

REX_TEST_CASE("SetName renames the profile and keeps the XUID", "[xam][user_profile]") {
  UserProfile profile(0, "User", true);
  const auto xuid = profile.GetXUID();
  profile.SetName("Renamed");
  CHECK(profile.GetName() == "Renamed");
  CHECK(profile.GetXUID() == xuid);
}

REX_TEST_CASE("SetName is safe against a concurrent name reader", "[xam][user_profile]") {
  UserProfile profile(0, "Alpha", true);
  std::atomic<bool> stop{false};
  std::atomic<bool> torn{false};
  std::thread reader([&] {
    while (!stop) {
      const auto name = profile.GetName();
      if (name != "Alpha" && name != "Beta") torn = true;
    }
  });
  for (int i = 0; i < 2000; ++i) {
    profile.SetName(i % 2 ? "Alpha" : "Beta");
  }
  stop = true;
  reader.join();
  CHECK_FALSE(torn);
}

namespace rex::xam {
bool XuidNamesLocalPlayer(const live::Config& config, u32 user_index, u64 offline_xuid, u64 xuid);
}

REX_TEST_CASE("Online XUID resolves to player 1 only while Live is configured",
              "[xam][user_profile]") {
  using rex::xam::XuidNamesLocalPlayer;
  const uint64_t offline = 0xB13EBABEBABEBABEull;
  const uint64_t online = rex::xam::live::OnlineXuid(offline);
  rex::xam::live::Config off;
  rex::xam::live::Config on;
  on.api_url = "http://127.0.0.1:9";
  CHECK(XuidNamesLocalPlayer(off, 0, offline, offline));
  CHECK_FALSE(XuidNamesLocalPlayer(off, 0, offline, online));
  CHECK(XuidNamesLocalPlayer(on, 0, offline, offline));
  CHECK(XuidNamesLocalPlayer(on, 0, offline, online));
  CHECK_FALSE(XuidNamesLocalPlayer(on, 1, offline, online));
  CHECK_FALSE(XuidNamesLocalPlayer(on, 0, offline, 0));
}

REX_TEST_CASE("Sign-in info reports the offline profile when Live is off", "[xam][user_profile]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 info = c.Alloc(40);
    CHECK(c.XAM("XamUserGetSigninInfo", {0, 0, info}) == rex::kernel::X_E_SUCCESS);
    CHECK(c.XAM("XamUserGetSigninInfo", {1, 0, info}) == rex::kernel::X_E_NO_SUCH_USER);
    const u32 index = c.Alloc(4);
    CHECK(c.XAM("XamUserGetIndexFromXUID", {0xB13EBABEBABEBABEull, 0, index}) ==
          rex::kernel::X_E_SUCCESS);
  });
}
