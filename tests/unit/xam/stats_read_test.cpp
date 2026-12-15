// SPDX-License-Identifier: 0BSD
// XUserReadStats fills one row per asked-for XUID in each view, so titles that read view 0, row 0
// without checking the row count (an end-of-level high-score compare) see an unranked player.
#include "rex_test.h"

#include <filesystem>

#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>

#include "kernel/kernel_fixture.h"
#include "kernel/module_registry.h"
#include "kernel/title_image.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kXGIApp = 0xFB;
constexpr u32 kReadStats = 0x000B0021;
constexpr u32 kSpecSize = 136;
constexpr u64 kXuid = 0xE000123456789ABCull;

// Sends the 28-byte XUserReadStats message the way the title's XDK wrapper does.
u32 ReadStats(Caller& c, u32 xuids, u32 specs, u32 spec_count, u32 size, u32 results) {
  const u32 args = c.Alloc(28);
  c.Store32(args + 0, 0);  // title id 0: the running title
  c.Store32(args + 4, 1);
  c.Store32(args + 8, xuids);
  c.Store32(args + 12, spec_count);
  c.Store32(args + 16, specs);
  c.Store32(args + 20, size);
  c.Store32(args + 24, results);
  return c.XAM("XMsgInProcessCall", {kXGIApp, kReadStats, args, 28});
}
}  // namespace

REX_TEST_CASE("XUserReadStats gives each view a row for the asked-for player",
              "[xam][kernel][stats]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 xuids = c.Alloc(8);
    c.Store64(xuids, kXuid);
    const u32 specs = c.Alloc(2 * kSpecSize);
    c.Store32(specs + 0, 61);  // view with no columns, as a high-score compare asks
    c.Store32(specs + 4, 0);
    c.Store32(specs + kSpecSize + 0, 5);  // view with columns 3 and 7
    c.Store32(specs + kSpecSize + 4, 2);
    c.Store32(specs + kSpecSize + 8, (3u << 16) | 7u);
    // The title's own size formula: 8 + specs * (16 + 52 * xuids) + xuids * columns * 28.
    const u32 size = 8 + 2 * (16 + 52) + 2 * 28;
    const u32 results = c.Alloc(size);
    for (u32 i = 0; i < size; i += 4)
      c.Store32(results + i, 0xCDCDCDCD);  // heap garbage

    REQUIRE(ReadStats(c, xuids, specs, 2, size, results) == rex::kernel::X_E_SUCCESS);

    CHECK(c.Load32(results + 0) == 2);
    const u32 views = c.Load32(results + 4);
    for (u32 v = 0; v < 2; ++v) {
      const u32 view = views + v * 16;
      CHECK(c.Load32(view + 0) == (v ? 5u : 61u));
      CHECK(c.Load32(view + 8) == 1);
      const u32 row = c.Load32(view + 12);
      REQUIRE(row != 0);
      CHECK(c.Load32(row + 0) == static_cast<u32>(kXuid >> 32));
      CHECK(c.Load32(row + 4) == static_cast<u32>(kXuid));
      CHECK(c.Load32(row + 8) == 0);   // dwRank: unranked
      CHECK(c.Load32(row + 16) == 0);  // i64Rating, the field the title compares
      CHECK(c.Load32(row + 20) == 0);
      CHECK(c.Load32(row + 40) == (v ? 2u : 0u));
      CHECK(c.Load32(row + 44) + (v ? 48u : 0u) <= results + size);
      if (v) {
        const u32 columns = c.Load32(row + 44);
        CHECK(c.Load32(columns + 0) >> 16 == 3);
        CHECK(c.Load8(columns + 8) == 0xFF);  // XUSER_DATA_TYPE_NULL
        CHECK(c.Load32(columns + 24) >> 16 == 7);
        CHECK(c.Load8(columns + 24 + 8) == 0xFF);
      }
    }
  });
}

REX_TEST_CASE("XUserReadStats refuses a results buffer too small for the rows",
              "[xam][kernel][stats]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 xuids = c.Alloc(8);
    c.Store64(xuids, kXuid);
    const u32 specs = c.Alloc(kSpecSize);
    c.Store32(specs + 0, 61);
    const u32 results = c.Alloc(64);
    c.Store32(results, 0xCDCDCDCD);
    CHECK(ReadStats(c, xuids, specs, 1, 8 + 16 + 47, results) ==
          rex::kernel::XHRESULTFromWin32(rex::kernel::X_ERROR_INSUFFICIENT_BUFFER));
    CHECK(c.Load32(results) == 0xCDCDCDCD);
    CHECK(ReadStats(c, xuids, specs, 1, 8 + 16 + 48, 0) == rex::kernel::X_E_INVALIDARG);
  });
}

REX_TEST_CASE("XNetLogonGetTitleID gives the running title's id", "[xam][kernel][stats]") {
  KernelFixture fixture([](const std::filesystem::path& root) { rex::test::WriteTitle(root); });
  fixture.RunOnGuestThread([](Caller& c) {
    auto& modules = static_cast<rex::kernel::ModuleRegistry&>(c.GetRuntime().GetModuleRegistry());
    const auto title = modules.LoadUserModule("game:\\default.xex", false);
    REQUIRE(title);
    modules.SetExecutable(*title);
    CHECK(c.XAM("XNetLogonGetTitleID", {2}) == rex::test::kTitleId);
  });
}
