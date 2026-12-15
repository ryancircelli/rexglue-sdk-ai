// SPDX-License-Identifier: 0BSD
// Couch co-op: a pad connecting in slot 2 to 4 signs that slot's local profile in.
#include "rex_test.h"

#include <cstdlib>
#include <vector>

#include "kernel/kernel_fixture.h"
#include "xam/xam_state.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kSignInChanged = 0x0000000A;

/** Reads the sign-in change notifications a listener has queued, dropping any other kind. */
std::vector<u32> DrainSignInMasks(Caller& c, u32 listener) {
  const u32 id_ptr = c.Alloc(4);
  const u32 param_ptr = c.Alloc(4);
  std::vector<u32> masks;
  while (c.XAM("XNotifyGetNext", {listener, kSignInChanged, id_ptr, param_ptr}) == 1) {
    masks.push_back(c.Load32(param_ptr));
  }
  return masks;
}

/** Creates a listener and discards the startup notifications it is given. */
u32 NewListener(Caller& c) {
  const u32 listener = c.XAM("XamNotifyCreateListener", {~0ull, 0});
  DrainSignInMasks(c, listener);
  return listener;
}

}  // namespace

REX_TEST_CASE("One controller leaves only player 1 signed in", "[xam][user_profile]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto& xam = rex::xam::CurrentXAM();
    const u32 listener = NewListener(c);
    xam.OnPadConnected(0);
    CHECK(xam.GetSignedInUserMask() == 1);
    CHECK(c.XAM("XamUserGetSigninState", {0}) == 1);
    for (u32 slot = 1; slot < 4; ++slot) {
      CHECK(c.XAM("XamUserGetSigninState", {slot}) == 0);
    }
    CHECK(DrainSignInMasks(c, listener).empty());
  });
}

REX_TEST_CASE("Pads 2 to 4 connecting sign in their profiles and broadcast the change",
              "[xam][user_profile]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto& xam = rex::xam::CurrentXAM();
    const u32 listener = NewListener(c);
    xam.OnPadConnected(1);
    xam.OnPadConnected(2);
    xam.OnPadConnected(3);
    CHECK(DrainSignInMasks(c, listener) == std::vector<u32>{0b0011, 0b0111, 0b1111});
    for (u32 slot = 0; slot < 4; ++slot) {
      CHECK(c.XAM("XamUserGetSigninState", {slot}) == 1);
    }
    const u32 xuid = c.Alloc(8);
    CHECK(c.XAM("XamUserGetXUID", {2, 1, xuid}) == rex::kernel::X_E_SUCCESS);

    // A repeat connect or a slot past 4 changes nothing and says nothing.
    xam.OnPadConnected(1);
    xam.OnPadConnected(4);
    CHECK(xam.GetSignedInUserMask() == 0b1111);
    CHECK(DrainSignInMasks(c, listener).empty());
  });
}

REX_TEST_CASE("kernel.local_profile_count still signs profiles in at boot", "[xam][user_profile]") {
  setenv("REX_CVAR_KERNEL__LOCAL_PROFILE_COUNT", "3", 1);
  KernelFixture fixture;
  unsetenv("REX_CVAR_KERNEL__LOCAL_PROFILE_COUNT");
  fixture.RunOnGuestThread([](Caller& c) {
    auto& xam = rex::xam::CurrentXAM();
    CHECK(xam.GetSignedInUserMask() == 0b0111);
    CHECK(c.XAM("XamUserGetSigninState", {2}) == 1);
    CHECK(c.XAM("XamUserGetSigninState", {3}) == 0);
    // The fourth pad still joins on top of the configured three.
    const u32 listener = NewListener(c);
    xam.OnPadConnected(2);
    xam.OnPadConnected(3);
    CHECK(DrainSignInMasks(c, listener) == std::vector<u32>{0b1111});
  });
}
