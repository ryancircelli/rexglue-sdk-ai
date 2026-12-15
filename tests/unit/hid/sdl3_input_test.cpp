/**
 * @file        tests/unit/hid/sdl3_input_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <thread>
#include <vector>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/touch_input.h>
#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/utility.h>

#include "base/driver_context.h"
#include "base/module_group.h"
#include "base/module_registration.h"

namespace {

class TrackingContext final : public rex::IDriverContext {
 public:
  rex::ISettingsRegistry& GetSettingsRegistry() override { return REX_SETTINGS(); }
  rex::ILogger& GetLogger() override { return REX_LOGGER(); }
  rex::Result<void> RunOnUIThread(rex::MoveOnlyFunction<void()> fn) override {
    fn();
    return rex::Ok();
  }
  void PostToUIThread(rex::MoveOnlyFunction<void()> fn) override {
    posted.push_back(std::move(fn));
  }

  void RunPosted() {
    std::vector<rex::MoveOnlyFunction<void()>> run;
    run.swap(posted);
    for (auto& fn : run) {
      fn();
    }
  }

  std::vector<rex::MoveOnlyFunction<void()>> posted;
};

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexhid-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
  }

  std::unique_ptr<rex::hid::IInputDriver> Create() {
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> driver = registration->create();
        return std::unique_ptr<rex::hid::IInputDriver>(
            static_cast<rex::hid::IInputDriver*>(driver.release()));
      }
    }
    return nullptr;
  }

  rex::ModuleGroup group;
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "sdl3 devices are live after Initialize", "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  const u64 before = driver->GetDeviceRevision();
  REQUIRE(driver->Initialize(context).has_value());
  CHECK(driver->GetDeviceRevision() > before);

  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture,
                     "mappings file setting is hid.sdl.mappings_file with alias from "
                     "hid.mappings_file",
                     "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());

  auto found = REX_SETTINGS().Find("hid.sdl.mappings_file");
  REQUIRE(found.has_value());
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "hid.mappings_file", "pads.txt")
              .has_value());
  CHECK((*found)->GetText() == "pads.txt");

  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 exposes global virtual touch overlay on pad slot 0",
                     "[hid][sdl3][touch]") {
  struct ClearGuard {
    ~ClearGuard() { rex_touch_input_clear(); }
  } guard;
  rex_touch_input_clear();

  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  const u64 rev_before = driver->GetDeviceRevision();
  rex_touch_input_set(0.75f, 0.0f, 0.0f, -0.5f, 0.0f, 1.0f, static_cast<uint16_t>(rex::hid::kPadA), 1);
  CHECK(driver->GetDeviceRevision() > rev_before);

  std::vector<rex::hid::PadDevice> devices;
  driver->EnumerateDevices(devices);
  REQUIRE_FALSE(devices.empty());

  const auto state = driver->GetDeviceState(devices.front().id);
  REQUIRE(state.has_value());
  CHECK((state->buttons & rex::hid::kPadA) != 0);
  CHECK(state->right_trigger == 255);
  CHECK(state->thumb_lx == 24575);
  CHECK(state->thumb_ry == -16384);

  rex_touch_input_clear();
  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 SetDeviceVibration on virtual touch pad reaches rumble callback",
                     "[hid][sdl3][touch][rumble]") {
  struct ClearGuard {
    ~ClearGuard() { rex_touch_input_clear(); }
  } guard;
  rex_touch_input_clear();
  static std::vector<std::pair<uint16_t, uint16_t>> seen;
  seen.clear();
  rex_touch_input_set_rumble_callback(
      [](uint32_t, uint16_t l, uint16_t r, void*) { seen.emplace_back(l, r); }, nullptr);

  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());
  rex_touch_input_set(0, 0, 0, 0, 0, 0, 0, 1);

  std::vector<rex::hid::PadDevice> devices;
  driver->EnumerateDevices(devices);
  REQUIRE_FALSE(devices.empty());
  rex::hid::PadVibration vib{};
  vib.left_motor = 1000;
  vib.right_motor = 2000;
  REQUIRE(driver->SetDeviceVibration(devices.front().id, vib).has_value());
  REQUIRE(driver->SetDeviceVibration(devices.front().id, vib).has_value());  // deduped
  REQUIRE(seen.size() == 1);
  CHECK(seen[0] == std::make_pair<uint16_t, uint16_t>(1000, 2000));

  driver->Shutdown();
  context.RunPosted();
  CHECK(seen.size() == 2);  // Shutdown stops rumble
  CHECK(seen[1] == std::make_pair<uint16_t, uint16_t>(0, 0));
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 GetDeviceState is safe under concurrent virtual touch updates",
                     "[hid][sdl3][touch][concurrent]") {
  struct ClearGuard {
    ~ClearGuard() { rex_touch_input_clear(); }
  } guard;
  rex_touch_input_clear();

  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  rex_touch_input_set(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 1);
  std::vector<rex::hid::PadDevice> devices;
  driver->EnumerateDevices(devices);
  REQUIRE_FALSE(devices.empty());
  const rex::hid::PadDeviceID pad_id = devices.front().id;

  std::atomic<bool> done{false};
  std::atomic<u64> errors{0};
  std::thread writer([&] {
    for (u32 i = 1; i <= 5000; ++i) {
      const f32 v = static_cast<f32>(i & 0xFFu) / 255.0f;
      rex_touch_input_set(v, -v, -v, v, v, v, static_cast<uint16_t>(i & 0xFFu), 1);
    }
    done.store(true, std::memory_order_release);
  });

  std::vector<std::thread> poll_threads;
  poll_threads.reserve(4);
  for (u32 slot = 0; slot < 4; ++slot) {
    poll_threads.emplace_back([&] {
      while (!done.load(std::memory_order_acquire)) {
        const auto st = driver->GetDeviceState(pad_id);
        if (!st || st->left_trigger != st->right_trigger ||
            st->left_trigger != (st->buttons & 0xFFu)) {
          errors.fetch_add(1, std::memory_order_relaxed);
          break;
        }
      }
    });
  }

  writer.join();
  for (auto& th : poll_threads) {
    th.join();
  }
  CHECK(errors.load() == 0);

  rex_touch_input_clear();
  driver->Shutdown();
  context.RunPosted();
}
