/**
 * @file        tests/unit/ui/sdl3_ui_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <memory>
#include <string>

#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_video.h>

#include <rex/driver.h>
#include <rex/driver_registration.h>
#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_driver.h>
#include <rex/ui/ui_system.h>
#include <rex/ui/window.h>

#if REX_PLATFORM_MAC
#include <objc/message.h>
#include <objc/runtime.h>
#endif

#include "base/driver_context.h"
#include "base/module_group.h"
#include "base/module_registration.h"
#include "ui/sdl3/video_scope.h"

namespace {

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexui-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
  }

  std::unique_ptr<rex::ui::IUIDriver> Create() {
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kUI)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> driver = registration->create();
        return std::unique_ptr<rex::ui::IUIDriver>(
            static_cast<rex::ui::IUIDriver*>(driver.release()));
      }
    }
    return nullptr;
  }

  rex::ModuleGroup group;
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "the video driver setting is ui.sdl.video_driver with an alias",
                     "[ui][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  auto found = REX_SETTINGS().Find("ui.sdl.video_driver");
  REQUIRE(found.has_value());
  REQUIRE(
      REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "ui.video_driver", "dummy").has_value());
  CHECK((*found)->GetText() == "dummy");
  driver->Shutdown();
}

REX_TEST_CASE("a video scope pins the running video driver", "[ui][sdl3]") {
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy,offscreen");
  {
    rex::ui::sdl3::VideoScope video;
    REQUIRE(video.IsOk());
    const char* pinned = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    REQUIRE(pinned != nullptr);
    CHECK(std::string(pinned) == std::string(SDL_GetCurrentVideoDriver()));
  }
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
}

REX_TEST_CASE_METHOD(Fixture, "a window is resizable and scaled", "[ui][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "offscreen")
              .has_value());
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  if (!driver->HasDisplay()) {
    driver->Shutdown();
    SKIP("no display is available");
  }
  REQUIRE(driver->OpenWindow(rex::ui::WindowConfig{}).has_value());
  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  REQUIRE(windows != nullptr);
  REQUIRE(count > 0);
  const SDL_WindowFlags flags = SDL_GetWindowFlags(windows[0]);
  SDL_free(static_cast<void*>(windows));
  CHECK((flags & SDL_WINDOW_RESIZABLE) != 0);
  CHECK((flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) != 0);
  CHECK((flags & SDL_WINDOW_VULKAN) == 0);
  driver->Shutdown();
}

REX_TEST_CASE("ui.window_mode parses, validates, and defaults to normal", "[ui][sdl3][settings]") {
  CHECK(rex::ui::ParseWindowMode("normal") == rex::ui::WindowMode::kNormal);
  CHECK(rex::ui::ParseWindowMode("hidden") == rex::ui::WindowMode::kHidden);
  CHECK(rex::ui::ParseWindowMode("offscreen") == rex::ui::WindowMode::kOffscreen);
  CHECK(!rex::ui::ParseWindowMode("").has_value());
  CHECK(!rex::ui::ParseWindowMode("NORMAL").has_value());
  CHECK(!rex::ui::ParseWindowMode("minimized").has_value());

  CHECK(rex::ui::WindowModeToString(rex::ui::WindowMode::kNormal) == "normal");
  CHECK(rex::ui::WindowModeToString(rex::ui::WindowMode::kHidden) == "hidden");
  CHECK(rex::ui::WindowModeToString(rex::ui::WindowMode::kOffscreen) == "offscreen");

  rex::ui::UISettings ui_settings;
  CHECK(ui_settings.window_mode.Get() == "normal");
  CHECK(ui_settings.window_mode.Check("normal").has_value());
  CHECK(ui_settings.window_mode.Check("hidden").has_value());
  CHECK(ui_settings.window_mode.Check("offscreen").has_value());
  CHECK(!ui_settings.window_mode.Check("invalid").has_value());
  CHECK(!ui_settings.window_mode.Check("").has_value());
}

REX_TEST_CASE_METHOD(Fixture, "ui.window_mode=hidden keeps window hidden and non-activating",
                     "[ui][sdl3]") {
  rex::ui::UISettings ui_settings;
  REQUIRE(REX_SETTINGS().Register(ui_settings).has_value());
  auto unregister = rex::ScopeGuard([&] { REX_SETTINGS().Unregister(ui_settings); });
  REQUIRE(ui_settings.window_mode.SetText(rex::SettingLayer::kTitle, "hidden").has_value());

  auto driver = Create();
  REQUIRE(driver);
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "dummy")
              .has_value());
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());

  rex::ui::WindowConfig cfg;
  cfg.title = "HiddenTest";
  cfg.width = 640;
  cfg.height = 360;
  cfg.fullscreen = true;
  cfg.window_mode = rex::ui::WindowMode::kHidden;
  REQUIRE(driver->OpenWindow(cfg).has_value());
  CHECK(!driver->HasFocus());

  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  REQUIRE(windows != nullptr);
  REQUIRE(count > 0);
  const SDL_WindowFlags flags = SDL_GetWindowFlags(windows[0]);
  CHECK((flags & SDL_WINDOW_HIDDEN) != 0);
  CHECK((flags & SDL_WINDOW_FULLSCREEN) == 0);

  // RaiseWindow and SetFullscreen must stay no-ops in hidden mode.
  driver->RaiseWindow();
  driver->SetFullscreen(true, false, 0, 0, 0);
  const SDL_WindowFlags flags_after = SDL_GetWindowFlags(windows[0]);
  SDL_free(static_cast<void*>(windows));
  CHECK((flags_after & SDL_WINDOW_HIDDEN) != 0);
  CHECK((flags_after & SDL_WINDOW_FULLSCREEN) == 0);

#if REX_PLATFORM_MAC
  const char* bg_hint = SDL_GetHint(SDL_HINT_MAC_BACKGROUND_APP);
  REQUIRE(bg_hint != nullptr);
  CHECK(std::string_view(bg_hint) == "1");
  id app = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      reinterpret_cast<id>(objc_getClass("NSApplication")), sel_registerName("sharedApplication"));
  const long policy = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(
      app, sel_registerName("activationPolicy"));
  CHECK(policy == 2);  // NSApplicationActivationPolicyProhibited
#endif

  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "ui.window_mode=offscreen creates offscreen surface without window",
                     "[ui][sdl3]") {
  rex::ui::UISettings ui_settings;
  REQUIRE(REX_SETTINGS().Register(ui_settings).has_value());
  auto unregister = rex::ScopeGuard([&] { REX_SETTINGS().Unregister(ui_settings); });
  REQUIRE(ui_settings.window_mode.SetText(rex::SettingLayer::kTitle, "offscreen").has_value());

  auto driver = Create();
  REQUIRE(driver);
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "dummy")
              .has_value());
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());

  rex::ui::WindowConfig cfg;
  cfg.title = "OffscreenTest";
  cfg.width = 800;
  cfg.height = 450;
  cfg.fullscreen = true;
  cfg.window_mode = rex::ui::WindowMode::kOffscreen;
  REQUIRE(driver->OpenWindow(cfg).has_value());
  CHECK(!driver->HasFocus());

  const auto size = driver->GetWindowSize();
  CHECK(size.width_px == 800);
  CHECK(size.height_px == 450);

#if REX_PLATFORM_MAC
  CHECK(!driver->HasInteractiveWindow());
  auto native = driver->GetNativeWindow();
  REQUIRE(native.has_value());
  CHECK(native->type == rex::NativeWindow::Type::kCocoa);
  CHECK(native->layer != nullptr);
  id app = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      reinterpret_cast<id>(objc_getClass("NSApplication")), sel_registerName("sharedApplication"));
  const long policy = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(
      app, sel_registerName("activationPolicy"));
  CHECK(policy == 2);  // NSApplicationActivationPolicyProhibited
#endif

  driver->Shutdown();
}
