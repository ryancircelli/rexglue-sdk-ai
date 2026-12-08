// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/kernel/xam_ui_backfill_test.cpp
 * @brief       Offline guide panels, XUI heap, NUI and portal answers ported from the stub backfill
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::ReadBytes;

REX_TEST_CASE("offline guide panels open and close for a signed-in user", "[kernel][xam][ui]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.XAM("XamShowFriendsUI", {0}) == 0);
    CHECK(c.XAM("XamShowAchievementsUI", {4}) == 0x525);  // NO_SUCH_USER
    CHECK(c.XAM("XamShowMarketplaceUIEx", {0, 25, 0, 0, 0, 0, 0, 0}) == 0x57);
    CHECK(c.XAM("XamShowGoldUpgradeUI", {0, 0, 0}) == 0x65B);
    CHECK(c.XAM("XamShowNuiHardwareRequiredUI", {1}) == 0x57);
  });
}

REX_TEST_CASE("the XUI heap allocates, grows, copies strings and frees", "[kernel][xam][ui]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.XAM("XuiAlloc", {0}) == 0);
    const u32 block = c.XAM("XuiAlloc", {8});
    REQUIRE(block != 0);
    c.Store32(block, 0x11223344);
    const u32 grown = c.XAM("XuiRealloc", {block, 64});
    REQUIRE(grown != 0);
    CHECK(c.Load32(grown) == 0x11223344);
    CHECK(c.XAM("XuiRealloc", {0x1000, 16}) == 0);  // not an XUI block

    const u32 source = c.Alloc(8);
    c.Store32(source, 0x00680069);  // u"hi"
    c.Store32(source + 4, 0);
    const u32 out = c.Alloc(4);
    REQUIRE(c.XAM("XuiCopyString", {out, source}) == 0);
    CHECK(ReadBytes(c, c.Load32(out), 6) == ReadBytes(c, source, 6));
    CHECK(c.XAM("XuiCopyString", {0, source}) == 0x80070057);
    c.XAM("XuiFree", {c.Load32(out)});
    c.XAM("XuiFree", {grown});
    CHECK(c.XAM("XuiDefault_True") == 1);
    CHECK(c.XAM("XuiHandleIsValid", {grown}) == 0);
  });
}

REX_TEST_CASE("NUI, portal and avatar calls answer as if nothing is attached", "[kernel][xam][ui]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.XAM("XamNuiSkeletonGetBestSkeletonIndex", {0}) == 0xFFFFFFFF);
    CHECK(c.XAM("XamNuiHudSetEngagedTrackingID", {1}) == 0x80004005);
    CHECK(c.XAM("XamNuiHudSetEngagedTrackingID", {0}) == 0);
    CHECK(c.XAM("XamNuiGetDepthCalibration", {0}) == 0x80070057);
    CHECK(c.XAM("XamNuiGetDepthCalibration", {c.Alloc(0x30)}) == 0xD000000F);

    const u32 buffer = c.Alloc(0x20);
    const u32 length = c.Alloc(4);
    const u32 state = c.Alloc(4);
    c.Store32(length, 0x20);
    CHECK(c.XAM("XamInputNonControllerGetRawEx", {5, buffer, length, state}) == 0x48F);
    CHECK(c.XAM("XamInputNonControllerGetRawEx", {4, buffer, length, state}) == 0x57);
    CHECK(c.XAM("XamInputNonControllerSetRaw", {0x21, buffer}) == 0x57);

    const u32 sizes = c.Alloc(8);
    c.Store32(sizes, 0xFFFFFFFF);
    c.Store32(sizes + 4, 0xFFFFFFFF);
    CHECK(c.XAM("XamAvatarGetAssetsResultSize", {0, sizes, sizes + 4}) == 0);
    CHECK(c.Load32(sizes) == 0);
    CHECK(c.Load32(sizes + 4) == 0);
  });
}
