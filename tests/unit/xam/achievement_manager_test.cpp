/**
 * @file        tests/unit/xam/achievement_manager_test.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "rex_test.h"

#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/ppc/image.h>
#include <rex/xam/achievement_callback.h>
#include "xam/achievement_manager.h"
#if !REX_PLATFORM_WIN32
#include <dlfcn.h>
#endif
#include "kernel/title_fixture.h"
#include "temp_folder.h"
#include "file_text.h"
#include "kernel/title_state.h"

namespace {

using rex::test::WriteText;

rex::Achievement BuildAchievement(u32 id, std::string label) {
  rex::Achievement info;
  info.id = id;
  info.label = std::move(label);
  info.description = "Unlocked";
  info.unachieved_description = "Locked";
  info.image_id = id + 100;
  info.gamerscore = 10;
  return info;
}

}  // namespace

REX_TEST_CASE("achievement metadata layers embedded, TOML, and recomp entries",
              "[xam][achievements]") {
  rex::test::TempFolder temp("rex_achievement_metadata_");
  auto metadata_path = temp.path / "achievements.toml";
  WriteText(metadata_path, R"(
[[achievements]]
id = 1
label = "Metadata override"
description = "Metadata unlocked"
unachieved_description = "Metadata locked"
icon_path = "custom/one.png"
image_id = 101
gamerscore = 20
flags = 3

[[achievements]]
id = 2
label = "Metadata addition"
description = "Second unlocked"
unachieved_description = "Second locked"
image_id = 202
gamerscore = 30
flags = 4
)");

  rex::xam::AchievementManager manager;
  manager.ReplaceAchievements({BuildAchievement(1, "Embedded")});
  REQUIRE(manager.LoadMetadataFile(metadata_path).has_value());

  const auto achievements = manager.ListAchievements();
  const auto first = std::ranges::find(achievements, 1u, &rex::Achievement::id);
  REQUIRE(first != achievements.end());
  CHECK(first->label == "Metadata override");
  CHECK(first->icon_path == "custom/one.png");
  CHECK(achievements.size() == 2);

  REQUIRE(manager.RegisterAchievement(BuildAchievement(2, "Recomp override")).has_value());
  const auto updated = manager.ListAchievements();
  const auto second = std::ranges::find(updated, 2u, &rex::Achievement::id);
  REQUIRE(second != updated.end());
  CHECK(second->label == "Recomp override");
}

REX_TEST_CASE("an achievement batch with an invalid id registers nothing", "[xam][achievements]") {
  rex::xam::AchievementManager manager;
  const std::array batch{BuildAchievement(1, "One"), BuildAchievement(0, "Reserved"),
                         BuildAchievement(2, "Two")};
  const auto registered = manager.RegisterAchievements(batch);
  REQUIRE_FALSE(registered);
  CHECK(registered.error().category == rex::ErrorCategory::kValidation);
  CHECK(manager.ListAchievements().empty());
}

REX_TEST_CASE("a valid achievement batch registers every entry", "[xam][achievements]") {
  rex::xam::AchievementManager manager;
  const std::array batch{BuildAchievement(1, "One"), BuildAchievement(2, "Two")};
  REQUIRE(manager.RegisterAchievements(batch));
  CHECK(manager.ListAchievements().size() == 2);
}

REX_TEST_CASE("achievement notifications follow the unlock request", "[xam][achievements]") {
  rex::xam::AchievementManager manager;
  REQUIRE(manager.RegisterAchievement(BuildAchievement(1, "One")).has_value());
  REQUIRE(manager.RegisterAchievement(BuildAchievement(2, "Two")).has_value());

  int notification_count = 0;
  auto notification_listener = manager.RegisterNotificationCallback(
      [&](const rex::xam::AchievementEvent&) { ++notification_count; });

  CHECK(manager.UnlockAchievement(1) == rex::xam::AchievementUnlockResult::kUnlocked);
  CHECK(notification_count == 0);

  CHECK(manager.UnlockAchievement(1, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kAlreadyUnlocked);
  CHECK(notification_count == 0);

  CHECK(manager.UnlockAchievement(2, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kUnlocked);
  CHECK(notification_count == 1);

  notification_listener.Reset();
  CHECK(manager.UnlockAchievement(3) == rex::xam::AchievementUnlockResult::kUnknownAchievement);
  CHECK(notification_count == 1);
}

REX_TEST_CASE("achievement unlock state persists across manager instances", "[xam][achievements]") {
  rex::test::TempFolder temp("rex_achievement_save_");
  auto save_path = temp.path / "saves" / "12345678.toml";

  rex::xam::AchievementManager first;
  REQUIRE(first.RegisterAchievement(BuildAchievement(1, "One")).has_value());
  first.SetUnlockSavePath(save_path);
  REQUIRE(first.UnlockAchievement(1) == rex::xam::AchievementUnlockResult::kUnlocked);
  REQUIRE(std::filesystem::exists(save_path));
  auto unlock_time = first.GetUnlockTime(1);
  REQUIRE(unlock_time.has_value());

  rex::xam::AchievementManager second;
  REQUIRE(second.RegisterAchievement(BuildAchievement(1, "One")).has_value());
  second.SetUnlockSavePath(save_path);
  second.LoadUnlockState();
  CHECK(second.IsUnlocked(1));
  CHECK(second.GetUnlockTime(1) == unlock_time);
}

REX_TEST_CASE("achievement unlock saves serialize concurrent writers", "[xam][achievements]") {
  rex::test::TempFolder temp("rex_achievement_concurrent_save_");
  auto save_path = temp.path / "saves" / "12345678.toml";

  rex::xam::AchievementManager manager;
  manager.SetUnlockSavePath(save_path);
  for (u32 id = 1; id <= 8; ++id) {
    REQUIRE(manager.RegisterAchievement(BuildAchievement(id, "Achievement " + std::to_string(id)))
                .has_value());
  }

  std::vector<std::thread> threads;
  for (u32 id = 1; id <= 8; ++id) {
    threads.emplace_back([&manager, id]() { static_cast<void>(manager.UnlockAchievement(id)); });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  rex::xam::AchievementManager reloaded;
  reloaded.SetUnlockSavePath(save_path);
  for (u32 id = 1; id <= 8; ++id) {
    REQUIRE(reloaded.RegisterAchievement(BuildAchievement(id, "Achievement " + std::to_string(id)))
                .has_value());
  }
  reloaded.LoadUnlockState();
  for (u32 id = 1; id <= 8; ++id) {
    CHECK(reloaded.IsUnlocked(id));
  }
}

REX_TEST_CASE("runtime metadata root overrides legacy metadata discovery", "[xam][achievements]") {
  rex::test::TempFolder temp("rex_metadata_root_");
  auto game_root = temp.path / "game";
  auto local_metadata = game_root / "metadata" / "achievements.toml";
  auto parent_metadata = temp.path / "metadata" / "achievements.toml";
  auto explicit_metadata = temp.path / "custom" / "achievements.toml";
  WriteText(local_metadata, "local");
  WriteText(parent_metadata, "parent");
  WriteText(explicit_metadata, "explicit");

  {
    rex::test::LoadedTitle loaded(
        {}, false, [&] { REQUIRE(rex::kernel::GetTitlePaths().game_root.Set(game_root)); });
    rex::kernel::TitleRuntime& runtime = loaded.runtime;
    CHECK(StateOf(runtime).FindMetadataPath("achievements.toml") == local_metadata);

    std::filesystem::remove(local_metadata);
    CHECK(StateOf(runtime).FindMetadataPath("achievements.toml") == parent_metadata);
  }

  {
    rex::test::LoadedTitle loaded({}, false, [&] {
      REQUIRE(rex::kernel::GetTitlePaths().game_root.Set(game_root));
      REQUIRE(rex::kernel::GetTitlePaths().metadata_root.Set(temp.path / "custom"));
    });
    rex::kernel::TitleRuntime& runtime = loaded.runtime;
    CHECK(StateOf(runtime).FindMetadataPath("achievements.toml") == explicit_metadata);
    CHECK_FALSE(StateOf(runtime).FindMetadataPath("missing.toml"));
  }
}

REX_TEST_CASE("embedded metadata assets resolve by metadata relative path", "[xam][achievements]") {
  static constexpr u8 kIconBytes[] = {0x89, 0x50, 0x4E, 0x47};
  REQUIRE(rex::ppc::RegisterEmbeddedMetadataAsset("icons/custom/unit-test.png", kIconBytes,
                                                  sizeof(kIconBytes)));

  auto asset = rex::ppc::FindEmbeddedMetadataAsset(std::filesystem::path("icons") / "custom" /
                                                   "unit-test.png");
  if (!asset) {
    FAIL("the embedded asset is not registered");
    return;
  }
  REQUIRE(asset->bytes.size() == sizeof(kIconBytes));
  CHECK(asset->bytes[0] == 0x89);
  CHECK(asset->bytes[1] == 0x50);
  CHECK(asset->bytes[2] == 0x4E);
  CHECK(asset->bytes[3] == 0x47);
}

REX_TEST_CASE("the unlock save is found under names that differ in case",
              "[xam][achievements][case]") {
  rex::test::TempFolder temp("rex_achievement_save_case_");
  std::filesystem::create_directories(temp.path / "Achievements");
  std::ofstream(temp.path / "Achievements" / "abcdef01.json") << "";
  const auto found = rex::xam::ResolveUnlockSavePath(temp.path, 0xABCDEF01);
  CHECK(std::filesystem::exists(found));
}

REX_TEST_CASE("dropping the guard unsubscribes the notification callback", "[xam][achievements]") {
  rex::xam::AchievementManager manager;
  REQUIRE(manager.RegisterAchievement(BuildAchievement(1, "One")).has_value());
  int notification_count = 0;
  {
    auto notification_guard = manager.RegisterNotificationCallback(
        [&](const rex::xam::AchievementEvent&) { ++notification_count; });
  }
  CHECK(manager.UnlockAchievement(1, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kUnlocked);
  CHECK(notification_count == 0);
}

namespace {

struct ScopedAchievementCallbackReset {
  ~ScopedAchievementCallbackReset() { rex_set_achievement_callback(nullptr, nullptr); }
};

struct CapturedToast {
  uint32_t title_id = 0;
  uint32_t achievement_id = 0;
  uint32_t gamerscore = 0;
  std::string name;
  std::string description;
};

struct ToastCaptureContext {
  std::mutex mutex;
  std::vector<CapturedToast> events;
};

void CaptureToastCallback(uint32_t title_id, uint32_t achievement_id, uint32_t gamerscore,
                          const char* name_utf8, const char* description_utf8, void* user_data) {
  auto* ctx = static_cast<ToastCaptureContext*>(user_data);
  std::lock_guard lock(ctx->mutex);
  ctx->events.push_back(CapturedToast{
      .title_id = title_id,
      .achievement_id = achievement_id,
      .gamerscore = gamerscore,
      .name = name_utf8 ? name_utf8 : "",
      .description = description_utf8 ? description_utf8 : "",
  });
}

std::string ReadAllText(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

REX_TEST_CASE("C-ABI achievement callback fires with exact fields and never double-fires",
              "[xam][achievements]") {
  ScopedAchievementCallbackReset reset_guard;
  rex::test::TempFolder temp("rex_achievement_cabi_");

  ToastCaptureContext capture;
  rex_set_achievement_callback(&CaptureToastCallback, &capture);

  rex::xam::AchievementManager manager;
  rex::Achievement ach;
  ach.id = 1;
  ach.label = "Catch the Fever";
  ach.description = "Win a level with Extreme Fever — café \"deluxe\"";
  ach.unachieved_description = "Hidden hint";
  ach.gamerscore = 10;
  ach.flags = 0x00000009;  // type 1 + SHOWUNACHIEVED (not secret)
  REQUIRE(manager.RegisterAchievement(ach).has_value());
  manager.LoadUnlockStateFrom(temp.path, 0x58410889);

  CHECK(manager.UnlockAchievement(1, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kUnlocked);
  // Duplicate unlock must NOT double-fire the C-ABI callback.
  CHECK(manager.UnlockAchievement(1, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kAlreadyUnlocked);

  REQUIRE(capture.events.size() == 1);
  CHECK(capture.events[0].title_id == 0x58410889u);
  CHECK(capture.events[0].achievement_id == 1u);
  CHECK(capture.events[0].gamerscore == 10u);
  CHECK(capture.events[0].name == "Catch the Fever");
  CHECK(capture.events[0].description == "Win a level with Extreme Fever — café \"deluxe\"");
}

REX_TEST_CASE("per-title JSON persistence reloads across restarts and prevents duplicate toasts",
              "[xam][achievements]") {
  ScopedAchievementCallbackReset reset_guard;
  rex::test::TempFolder temp("rex_achievement_json_persist_");

  rex::Achievement normal = BuildAchievement(1, "Catch the Fever");
  normal.description = "Score Extreme Fever";
  normal.gamerscore = 10;
  normal.flags = 0x00000009;  // SHOWUNACHIEVED set -> is_secret = false

  rex::Achievement secret = BuildAchievement(2, "Secret Master");
  secret.description = "Found the hidden peg";
  secret.gamerscore = 25;
  secret.flags = 0x00000001;  // SHOWUNACHIEVED clear -> is_secret = true

  std::optional<u64> first_time;
  std::optional<u64> second_time;
  {
    rex::xam::AchievementManager first;
    REQUIRE(first.RegisterAchievement(normal).has_value());
    REQUIRE(first.RegisterAchievement(secret).has_value());
    first.LoadUnlockStateFrom(temp.path, 0x58410889);

    REQUIRE(first.UnlockAchievement(1, rex::xam::AchievementNotification::kShow) ==
            rex::xam::AchievementUnlockResult::kUnlocked);
    REQUIRE(first.UnlockAchievement(2, rex::xam::AchievementNotification::kShow) ==
            rex::xam::AchievementUnlockResult::kUnlocked);
    first_time = first.GetUnlockTime(1);
    second_time = first.GetUnlockTime(2);
    REQUIRE(first_time.has_value());
    REQUIRE(second_time.has_value());
  }

  const auto json_path = temp.path / "achievements" / "58410889.json";
  REQUIRE(std::filesystem::exists(json_path));
  const std::string json_text = ReadAllText(json_path);
  CHECK(json_text.find("\"title_id\": \"58410889\"") != std::string::npos);
  CHECK(json_text.find("\"label\": \"Catch the Fever\"") != std::string::npos);
  CHECK(json_text.find("\"description\": \"Score Extreme Fever\"") != std::string::npos);
  CHECK(json_text.find("\"gamerscore\": 10") != std::string::npos);
  CHECK(json_text.find("\"unlocked_at_utc\": \"") != std::string::npos);
  CHECK(json_text.find("\"is_secret\": false") != std::string::npos);
  CHECK(json_text.find("\"is_secret\": true") != std::string::npos);

  // Restart with a fresh AchievementManager instance and an active C-ABI callback.
  ToastCaptureContext capture;
  rex_set_achievement_callback(&CaptureToastCallback, &capture);

  rex::xam::AchievementManager restarted;
  REQUIRE(restarted.RegisterAchievement(normal).has_value());
  REQUIRE(restarted.RegisterAchievement(secret).has_value());
  restarted.LoadUnlockStateFrom(temp.path, 0x58410889);

  CHECK(restarted.IsUnlocked(1));
  CHECK(restarted.IsUnlocked(2));
  CHECK(restarted.GetUnlockTime(1) == first_time);
  CHECK(restarted.GetUnlockTime(2) == second_time);

  // Re-unlocking persisted achievements after restart must NOT fire the callback.
  CHECK(restarted.UnlockAchievement(1, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kAlreadyUnlocked);
  CHECK(restarted.UnlockAchievement(2, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kAlreadyUnlocked);
  CHECK(capture.events.empty());
}

REX_TEST_CASE("null callback and concurrent callback registration/unregistration never crash",
              "[xam][achievements]") {
  ScopedAchievementCallbackReset reset_guard;

  // Clearing with null before any callback is registered must be a safe no-op.
  rex_set_achievement_callback(nullptr, nullptr);

  rex::xam::AchievementManager manager;
  manager.SetTitleId(0x415608C3);
  for (u32 id = 1; id <= 64; ++id) {
    REQUIRE(manager.RegisterAchievement(BuildAchievement(id, "Ach " + std::to_string(id)))
                .has_value());
  }

  // Unlocking with null callback must succeed without crashing.
  CHECK(manager.UnlockAchievement(1, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kUnlocked);

  // Self-unregistering inside the callback must not deadlock.
  std::atomic<int> self_unreg_calls{0};
  rex_set_achievement_callback(
      [](uint32_t, uint32_t, uint32_t, const char*, const char*, void* user_data) {
        auto* counter = static_cast<std::atomic<int>*>(user_data);
        counter->fetch_add(1, std::memory_order_relaxed);
        rex_set_achievement_callback(nullptr, nullptr);
      },
      &self_unreg_calls);
  CHECK(manager.UnlockAchievement(2, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kUnlocked);
  CHECK(manager.UnlockAchievement(3, rex::xam::AchievementNotification::kShow) ==
        rex::xam::AchievementUnlockResult::kUnlocked);
  CHECK(self_unreg_calls.load() == 1);

  // Concurrent register/unregister while unlocking across threads.
  std::atomic<int> concurrent_calls{0};
  std::atomic<bool> done{false};
  std::thread toggler([&] {
    while (!done.load(std::memory_order_acquire)) {
      rex_set_achievement_callback(
          [](uint32_t, uint32_t, uint32_t, const char*, const char*, void* ud) {
            static_cast<std::atomic<int>*>(ud)->fetch_add(1, std::memory_order_relaxed);
          },
          &concurrent_calls);
      rex_set_achievement_callback(nullptr, nullptr);
    }
  });
  std::thread unlocker([&] {
    for (u32 id = 4; id <= 64; ++id) {
      CHECK(manager.UnlockAchievement(id, rex::xam::AchievementNotification::kShow) ==
            rex::xam::AchievementUnlockResult::kUnlocked);
    }
    done.store(true, std::memory_order_release);
  });
  unlocker.join();
  toggler.join();
  CHECK(concurrent_calls.load() >= 0);
}

REX_TEST_CASE("legacy TOML unlock saves migrate transparently to per-title JSON",
              "[xam][achievements]") {
  rex::test::TempFolder temp("rex_achievement_legacy_toml_");
  const auto legacy_path = temp.path / "achievements" / "58410889.toml";
  WriteText(legacy_path, "[unlocked.1]\nfiletime = 133800000000000000\n");

  rex::xam::AchievementManager manager;
  REQUIRE(manager.RegisterAchievement(BuildAchievement(1, "Legacy Unlock")).has_value());
  manager.LoadUnlockStateFrom(temp.path, 0x58410889);

  CHECK(manager.IsUnlocked(1));
  CHECK(manager.GetUnlockTime(1) == 133800000000000000ULL);
  const auto json_path = temp.path / "achievements" / "58410889.json";
  REQUIRE(std::filesystem::exists(json_path));
  CHECK(ReadAllText(json_path).find("\"label\": \"Legacy Unlock\"") != std::string::npos);
}

REX_TEST_CASE("JSON unlock saves parse ISO-8601 timestamps and survive malformed input",
              "[xam][achievements]") {
  rex::test::TempFolder temp("rex_achievement_json_edge_");
  const auto valid_path = temp.path / "achievements" / "58410889.json";
  WriteText(valid_path, R"({
    "schema_version": 1,
    "title_id": "58410889",
    "achievements": [
      {
        "id": 7,
        "title_id": "58410889",
        "label": "External Unlock",
        "description": "Imported from launcher",
        "gamerscore": 15,
        "unlocked_at_utc": "2026-06-15T12:30:45Z",
        "is_secret": true
      }
    ]
  })");

  rex::xam::AchievementManager manager;
  REQUIRE(manager.RegisterAchievement(BuildAchievement(7, "External Unlock")).has_value());
  manager.LoadUnlockStateFrom(temp.path, 0x58410889);
  CHECK(manager.IsUnlocked(7));
  auto ft = manager.GetUnlockTime(7);
  REQUIRE(ft.has_value());
  CHECK(*ft > 134000000000000000ULL);

  // Malformed JSON must not crash or mark anything unlocked.
  const auto bad_path = temp.path / "achievements" / "DEADBEEF.json";
  WriteText(bad_path, "{ not valid json !!!");
  rex::xam::AchievementManager broken;
  REQUIRE(broken.RegisterAchievement(BuildAchievement(1, "One")).has_value());
  broken.LoadUnlockStateFrom(temp.path, 0xDEADBEEF);
  CHECK_FALSE(broken.IsUnlocked(1));
}

#if !REX_PLATFORM_WIN32 && defined(REX_TEST_XAM_PATH)
REX_TEST_CASE("librexxam exports rex_set_achievement_callback for dlsym lookup",
              "[xam][achievements]") {
  void* handle = dlopen(REX_TEST_XAM_PATH, RTLD_LAZY | RTLD_LOCAL);
  REQUIRE(handle != nullptr);
  void* sym = dlsym(handle, "rex_set_achievement_callback");
  CHECK(sym != nullptr);
  dlclose(handle);
}
#endif
