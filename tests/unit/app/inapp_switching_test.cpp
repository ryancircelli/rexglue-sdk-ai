// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        tests/unit/app/inapp_switching_test.cpp
 * @brief       Back-to-back multi-run in-process game switching & iOS relaunch handoff tests.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"
#include "temp_folder.h"
#include "test_memory.h"
#include "kernel/title_entries.h"
#include "kernel/title_image.h"
#include "ui/ui_harness.h"
#include "xam/xam_state.h"
#include "base/app_state.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include <rex/app/app.h>
#include <rex/cli.h>
#include <rex/game_api.h>
#include <rex/game_info.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/launch_request.h>
#include <rex/path_settings.h>
#include <rex/platform/thread.h>
#include <rex/settings_registry.h>
#include <rex/ui/guide.h>
#include <rex/ui/ios_host_surface_c.h>
#include <rex/ui/ui_system.h>

namespace {

using namespace std::chrono_literals;

bool HasGuidePage(std::string_view id) {
  for (const auto& page : rex::ui::guide::Pages()) {
    if (page.id == id) {
      return true;
    }
  }
  return false;
}

std::string SettingText(std::string_view name) {
  auto found = REX_SETTINGS().Find(name);
  if (!found) {
    return {};
  }
  return (*found)->GetText();
}

class SwitchGameApp final : public rex::test::ObjectApp<rex::GameApp> {
 public:
  SwitchGameApp(std::string_view app_name, const rex::ppc::PPCImage& image,
                rex::GameRegistrarFn registrar, std::filesystem::path app_root)
      : ObjectApp(app_name, image, registrar), app_root_(std::move(app_root)) {
    static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
    rex::test_ui::g_ui.has_display = true;
  }

 protected:
  rex::AppSysRequirements GetRequirements() const override { return {}; }

  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.push_back(&ui_provider_);
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, app_root_.string()));
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "fake"));
    return GameApp::OnConfigure(settings);
  }

 private:
  std::filesystem::path app_root_;
  rex::test_ui::FakeUIProvider ui_provider_;
};

std::filesystem::path g_beta_game_root;
std::atomic<int> g_alpha_shutdown_calls{0};
std::atomic<int> g_beta_shutdown_calls{0};

constexpr std::string_view kAlphaManifest = R"(
[game]
name = "alpha"
title_ids = ["454107D9"]

[defaults]
"runtime.title_memory_mb" = 400

[[guide.pages]]
title = "Alpha Settings"
description = "Alpha-only page"

[[guide.pages.settings]]
label = "Alpha FOV"
cvar = "guest.alpha_fov"
type = "choice"
choices = ["default", "90"]

[[guest.variables]]
name = "alpha_fov"
type = "f32"
address = 0x82001000
description = "Alpha field of view"
)";

constexpr std::string_view kBetaManifest = R"(
[game]
name = "beta"
title_ids = ["415608C3"]

[[guide.pages]]
title = "Beta Settings"
description = "Beta-only page"

[[guide.pages.settings]]
label = "Beta HUD"
cvar = "guest.beta_hud"
type = "toggle"

[[guest.variables]]
name = "beta_hud"
type = "u8"
address = 0x82002000
description = "Beta HUD toggle"
)";

void RegisterAlphaGame(rex::GameApi& api) {
  rex::UseGameManifest(api, kAlphaManifest, "alpha.toml");
  rex::ui::guide::RegisterListProvider("alpha_mods", [] {
    return std::vector<rex::ui::guide::Item>{};
  });
  rex::ui::guide::Page custom;
  custom.id = "alpha.custom";
  custom.title = "Alpha Custom";
  rex::ui::guide::RegisterPage(std::move(custom));
  api.OnShutdown([](rex::GameApp&) { g_alpha_shutdown_calls.fetch_add(1); });
}

void RegisterBetaGame(rex::GameApi& api) {
  rex::UseGameManifest(api, kBetaManifest, "beta.toml");
  api.OnConfigurePaths([](rex::GameApp&, rex::PathConfig& paths) {
    if (paths.game_data_root.empty()) {
      paths.game_data_root = g_beta_game_root;
    }
  });
  api.OnShutdown([](rex::GameApp&) { g_beta_shutdown_calls.fetch_add(1); });
}

}  // namespace

REX_TEST_CASE("iOS pending relaunch C ABI and staged incoming launch round-trip cleanly",
              "[app][base][inapp_switching]") {
  // Start clean.
  rex_ios_set_pending_relaunch(nullptr, nullptr);
  rex::ClearIncomingLaunch();

  char mod_buf[64] = "sentinel";
  char args_buf[64] = "sentinel";
  CHECK(rex_ios_take_pending_relaunch(mod_buf, sizeof(mod_buf), args_buf, sizeof(args_buf)) == 0);
  CHECK(std::string(mod_buf).empty());
  CHECK(std::string(args_buf).empty());

  // Set companion module + args and verify single-shot consumption.
  rex_ios_set_pending_relaunch("default_mp.xex", "--mode=zombies");
  CHECK(rex_ios_take_pending_relaunch(mod_buf, sizeof(mod_buf), args_buf, sizeof(args_buf)) == 1);
  CHECK(std::string(mod_buf) == "default_mp.xex");
  CHECK(std::string(args_buf) == "--mode=zombies");

  // Second take must see nothing pending.
  CHECK(rex_ios_take_pending_relaunch(mod_buf, sizeof(mod_buf), args_buf, sizeof(args_buf)) == 0);

  // Small buffer truncation stays safely NUL-terminated.
  rex_ios_set_pending_relaunch("default_mp.xex", "1234567890");
  char tiny_mod[5]{};
  char tiny_args[4]{};
  CHECK(rex_ios_take_pending_relaunch(tiny_mod, sizeof(tiny_mod), tiny_args, sizeof(tiny_args)) ==
        1);
  CHECK(std::string(tiny_mod) == "defa");
  CHECK(std::string(tiny_args) == "123");

  // Staged incoming launch preserves raw binary LaunchRequest bytes across in-process relaunch.
  rex::LaunchRequest staged;
  staged.path = "game:\\default_mp.xex";
  staged.flags = 0x1234u;
  staged.data_present = true;
  staged.data = {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02};
  rex::StageIncomingLaunch(staged);

  auto taken = rex::TakeIncomingLaunch();
  REQUIRE(taken.has_value());
  CHECK(taken->path == "game:\\default_mp.xex");
  CHECK(taken->flags == 0x1234u);
  CHECK(taken->data_present);
  CHECK(taken->data == std::vector<rex::u8>{0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02});
  REQUIRE(rex::IncomingLaunch().has_value());

  // Next normal launch with nothing staged clears IncomingLaunch() too.
  CHECK_FALSE(rex::TakeIncomingLaunch().has_value());
  CHECK_FALSE(rex::IncomingLaunch().has_value());

  // User-initiated rex_ios_request_shutdown() clears any pending relaunch & staged data.
  rex_ios_set_pending_relaunch("default.xex", "--campaign");
  rex::StageIncomingLaunch(staged);
  rex_ios_request_shutdown();
  CHECK(rex_ios_is_shutdown_requested() == 1);
  CHECK(rex_ios_take_pending_relaunch(mod_buf, sizeof(mod_buf), args_buf, sizeof(args_buf)) == 0);
  CHECK_FALSE(rex::TakeIncomingLaunch().has_value());
}

REX_TEST_CASE("Two back-to-back in-process GameApp runs reset all singletons, memory, and Guide",
              "[app][kernel][base][ui][memory][inapp_switching]") {
  rex::test::ReleaseTestMemory();
  g_alpha_shutdown_calls.store(0);
  g_beta_shutdown_calls.store(0);

  const rex::test::TempFolder root1("rex_inapp_switch_alpha_");
  const rex::test::TempFolder root2("rex_inapp_switch_beta_");
  const std::filesystem::path game1 = root1.path / "game";
  const std::filesystem::path game2 = root2.path / "game";
  rex::test::WriteTitle(game1);
  rex::test::WriteTitle(game2);
  g_beta_game_root = game2;

  const rex::u64 baseline_threads = rex::platform::detail::GetThreadCount();

  // ---- Run 1: Game Alpha (with CLI --title.game_root, manifest defaults, guest var, Guide pages) ----
  {
    rex::test::g_entry.Reset();
    rex::SetGameRegistrar(&RegisterAlphaGame);
    SwitchGameApp app("alpha", rex::test::MakeTitleImage(rex::test::kEventEntry),
                      &RegisterAlphaGame, root1.path);
    const std::vector<std::string> cli = {"--title.game_root=" + game1.string()};
    REQUIRE(app.Init(rex::CLIArgList::Parse(cli)));
    CHECK_FALSE(rex::app::IsShutdownRequested());
    CHECK(rex_ios_is_shutdown_requested() == 0);
    CHECK(rex::Game().short_name == "alpha");
    CHECK(SettingText("runtime.title_memory_mb") == "400");
    CHECK(SettingText("title.game_root") == game1.string());
    CHECK(REX_SETTINGS().Find("guest.alpha_fov").has_value());
    CHECK(HasGuidePage("alpha.settings.0"));
    CHECK(HasGuidePage("alpha.custom"));
    CHECK(rex::ui::guide::HasListProvider("alpha_mods"));

    REQUIRE(app.LaunchTitle());
    REQUIRE(REX_RUNTIME() != nullptr);

    // Trigger clean in-process shutdown via the iOS C ABI from a background thread.
    std::jthread stopper([] {
      while (rex::test::g_entry.handle == 0) {
        std::this_thread::sleep_for(1ms);
      }
      rex_ios_request_shutdown();
    });
    app.Run();
    stopper.join();

    CHECK(rex::app::IsShutdownRequested());
    CHECK(rex_ios_is_shutdown_requested() == 1);
    CHECK(app.Shutdown() == 0);
    rex::SetGameRegistrar(nullptr);
  }

  // Verify complete teardown after Run 1.
  CHECK(g_alpha_shutdown_calls.load() == 1);
  CHECK(REX_RUNTIME() == nullptr);
  CHECK(rex::Game().short_name == "rex");
  CHECK(rex::Game().guide_pages.empty());
  CHECK(rex::Game().guest_variables.empty());
  CHECK(rex::ui::guide::Pages().empty());
  CHECK_FALSE(rex::ui::guide::HasListProvider("alpha_mods"));
  CHECK_FALSE(REX_SETTINGS().Find("guest.alpha_fov").has_value());
  CHECK(rex::platform::detail::GetThreadCount() == baseline_threads);

  // ---- Simulate companion-XEX relaunch handoff (e.g. BO2 Campaign -> MP/Zombies) into Run 2 ----
  rex::LaunchRequest handoff;
  handoff.path = "game:\\default_mp.xex";
  handoff.flags = 0x5Au;
  handoff.data_present = true;
  handoff.data = {0xCA, 0xFE, 0xBA, 0xBE};
  rex::StageIncomingLaunch(handoff);
  rex_ios_set_pending_relaunch("default_mp.xex", "--zombies");

  char next_mod[64]{};
  char next_args[64]{};
  REQUIRE(rex_ios_take_pending_relaunch(next_mod, sizeof(next_mod), next_args, sizeof(next_args)) ==
          1);
  CHECK(std::string(next_mod) == "default_mp.xex");
  CHECK(std::string(next_args) == "--zombies");

  // ---- Run 2: Game Beta (no CLI --title.game_root, fresh GuestAddressSpace, fresh Guide & guest vars) ----
  {
    rex::test::g_entry.Reset();
    rex::SetGameRegistrar(&RegisterBetaGame);
    SwitchGameApp app("beta", rex::test::MakeTitleImage(rex::test::kEventEntry), &RegisterBetaGame,
                      root2.path);
    REQUIRE(app.Init(rex::CLIArgList::Parse(std::span<const std::string>{})));

    // Shutdown flags MUST be reset to false at start of Run 2!
    CHECK_FALSE(rex::app::IsShutdownRequested());
    CHECK(rex_ios_is_shutdown_requested() == 0);

    // GameInfo, settings, guest vars, and Guide MUST reflect Beta only (zero Alpha leakage!).
    CHECK(rex::Game().short_name == "beta");
    CHECK(SettingText("title.game_root") == game2.string());
    CHECK(SettingText("runtime.title_memory_mb") != "400");
    CHECK(REX_SETTINGS().Find("guest.beta_hud").has_value());
    CHECK_FALSE(REX_SETTINGS().Find("guest.alpha_fov").has_value());
    CHECK(HasGuidePage("beta.settings.0"));
    CHECK_FALSE(HasGuidePage("alpha.settings.0"));
    CHECK_FALSE(HasGuidePage("alpha.custom"));
    CHECK_FALSE(rex::ui::guide::HasListProvider("alpha_mods"));

    // Launch Title 2 -> maps a fresh 4.5 GiB GuestAddressSpace and delivers staged launch data to XAM!
    REQUIRE(app.LaunchTitle());
    REQUIRE(REX_RUNTIME() != nullptr);
    {
      const auto& loader = rex::xam::CurrentXAM().GetLoaderState();
      CHECK(loader.launch_data_present);
      CHECK(loader.launch_flags == 0x5Au);
      CHECK(loader.launch_data == std::vector<rex::u8>{0xCA, 0xFE, 0xBA, 0xBE});
    }

    std::jthread stopper([] {
      while (rex::test::g_entry.handle == 0) {
        std::this_thread::sleep_for(1ms);
      }
      rex_ios_request_shutdown();
    });
    app.Run();
    stopper.join();

    CHECK(app.Shutdown() == 0);
    rex::SetGameRegistrar(nullptr);
  }

  // Verify complete teardown after Run 2.
  CHECK(g_beta_shutdown_calls.load() == 1);
  CHECK(REX_RUNTIME() == nullptr);
  CHECK(rex::Game().short_name == "rex");
  CHECK(rex::ui::guide::Pages().empty());
  CHECK_FALSE(REX_SETTINGS().Find("guest.beta_hud").has_value());
  CHECK(rex::platform::detail::GetThreadCount() == baseline_threads);
}

TEST_CASE("C-ABI rex_ios_set_game_registrar binds and clears GameRegistrar",
          "[app][inapp_switching][ios]") {
  rex_ios_set_game_registrar(reinterpret_cast<void*>(&RegisterAlphaGame));
  CHECK(rex::GetGameRegistrar() == &RegisterAlphaGame);
  rex_ios_set_game_registrar(nullptr);
  CHECK(rex::GetGameRegistrar() == nullptr);
}

TEST_CASE("C-ABI rex_ios_set_backgrounded pauses GPU waiters until resume or shutdown",
          "[app][base][inapp_switching][ios]") {
  using namespace std::chrono_literals;
  rex::detail::ResetIOSShutdownState();
  rex_ios_set_backgrounded(false);
  CHECK_FALSE(rex_ios_is_backgrounded());
  CHECK_FALSE(rex_ios_wait_while_backgrounded());  // foreground: no wait

  // Resume wakes a waiter.
  rex_ios_set_backgrounded(true);
  CHECK(rex_ios_is_backgrounded());
  auto waiter = std::async(std::launch::async, [] { return rex_ios_wait_while_backgrounded(); });
  CHECK(waiter.wait_for(100ms) == std::future_status::timeout);
  rex_ios_set_backgrounded(false);
  REQUIRE(waiter.wait_for(5s) == std::future_status::ready);
  CHECK(waiter.get());
  CHECK_FALSE(rex_ios_is_backgrounded());

  // A shutdown request wakes a waiter while still backgrounded, and later waits do not block.
  rex_ios_set_backgrounded(true);
  auto exiting = std::async(std::launch::async, [] { return rex_ios_wait_while_backgrounded(); });
  CHECK(exiting.wait_for(100ms) == std::future_status::timeout);
  rex_ios_request_shutdown();
  const bool woke = exiting.wait_for(5s) == std::future_status::ready;
  rex_ios_set_backgrounded(false);  // unblocks the future's destructor if the check failed
  REQUIRE(woke);
  CHECK(exiting.get());
  rex_ios_set_backgrounded(true);
  CHECK_FALSE(rex_ios_wait_while_backgrounded());

  rex_ios_set_backgrounded(false);
  rex::detail::ResetIOSShutdownState();
}
