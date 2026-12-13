/**
 * @file        tests/unit/base/settings_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <rex/logging/logger.h>
#include <rex/platform/process.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/console_command.h>

#include "base/app_harness.h"
#include "base/process_control.h"

namespace {

using rex::SettingLayer;
using rex::test::HarnessApp;
using rex::test::RunInInit;

class AudioOwner final : public rex::SettingOwner {
 public:
  AudioOwner() : SettingOwner("audio") {}
  REX_SETTING(rex::f64, gain, 1.0, "Gain", rex::Range{0.0, 4.0});
  REX_SETTING(rex::i32, count, 3, "Count");
  REX_SETTING(std::string, mode, "fast", "Mode", rex::Allowed("fast", "slow"));
  REX_SETTING(bool, flag, false, "Flag");
  REX_SETTING(rex::u64, wide, 0, "Unsigned 64-bit value");
};

class NoSaveOwner final : public rex::SettingOwner {
 public:
  NoSaveOwner() : SettingOwner("private") {}
  REX_SETTING(rex::i32, token, 7, "Never persist", rex::kNoSave);
};

class AliasNamed final : public rex::SettingOwner {
 public:
  AliasNamed() : SettingOwner("bind") {}
  REX_SETTING(bool, debug, false, "Debug");
};

class LifeOwner final : public rex::SettingOwner {
 public:
  LifeOwner() : SettingOwner("life") {}
  REX_SETTING(rex::i32, startup, 1, "Startup", rex::kStartupOnly);
  REX_SETTING(rex::i32, launch, 1, "Until launch", rex::kUntilLaunch);
  REX_SETTING(rex::i32, restart, 5, "Restart", rex::kRestart);
  REX_SETTING(rex::i32, live, 1, "Live");
};

class PathOwner final : public rex::SettingOwner {
 public:
  PathOwner() : SettingOwner("tpath") {}
  REX_SETTING(std::filesystem::path, root, "/a", "Root");
  REX_SETTING(std::filesystem::path, log_root, "{tpath.root}/logs", "Logs");

  size_t CountOwned() const { return GetOwnedSettings().size(); }
  bool NamesRegistry() {
    const rex::SettingsRegistry* first = &REX_SETTINGS();
    return first == &REX_SETTINGS();
  }
};

std::filesystem::path TempFile(const char* name) {
  return std::filesystem::temp_directory_path() / name;
}

std::string ReadSettings(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

REX_TEST_CASE("settings: value for a later owner applies on register", "[base][settings]") {
  RunInInit([] {
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kFile, "audio.gain", "2.0"));
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(audio.gain.Get() == 2.0);
    REQUIRE(audio.gain.GetLayer() == SettingLayer::kFile);
  });
}

REX_TEST_CASE("settings: alias maps an old name", "[base][settings]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REX_SETTINGS().AddAlias("apu.old", "audio.gain");
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kFile, "apu.old", "0.5"));
    REQUIRE(audio.gain.Get() == 0.5);
  });
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> lines;
  sink.CopySince(0, lines);
  int notices = 0;
  for (const auto& line : lines) {
    notices += line.text.find("apu.old") != std::string::npos;
  }
  REQUIRE(notices == 1);
}

REX_TEST_CASE("settings: an old name still works in the environment", "[base][settings]") {
  RunInInit([] {
    AudioOwner audio;
    REX_SETTINGS().AddAlias("apu.old", "audio.gain");
    rex::platform::SetEnvironmentValue("REX_APU_OLD", "0.25");
    REQUIRE(REX_SETTINGS().Register(audio));  // a registering owner picks up the environment
    rex::platform::UnsetEnvironmentValue("REX_APU_OLD");
    REQUIRE(audio.gain.Get() == 0.25);
  });
}

REX_TEST_CASE("settings: a value waiting under a flat name moves when the alias is added",
              "[base][settings]") {
  // A plugin adds its flat-name aliases (metal_x -> gpu.metal.x) only when it loads, after the
  // manifest, config file and command line set values under the flat name.
  for (const SettingLayer layer :
       {SettingLayer::kTitle, SettingLayer::kFile, SettingLayer::kCommandLine}) {
    RunInInit([layer] {
      REQUIRE(REX_SETTINGS().SetText(layer, "apu_flat_gain", "0.75"));
      AudioOwner audio;
      REX_SETTINGS().AddAlias("apu_flat_gain", "audio.gain");
      REQUIRE(REX_SETTINGS().Register(audio));
      CHECK(audio.gain.Get() == 0.75);
      CHECK(audio.gain.GetLayer() == layer);
    });
  }
}

REX_TEST_CASE("settings: the new name beats a moved flat name at the same layer",
              "[base][settings]") {
  RunInInit([] {
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kFile, "audio.gain", "0.5"));
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kFile, "apu_flat_gain", "0.75"));
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kCommandLine, "apu_flat_gain", "0.25"));
    REX_SETTINGS().AddAlias("apu_flat_gain", "audio.gain");
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    CHECK(audio.gain.Get() == 0.25);  // the higher layer still wins
  });
}

REX_TEST_CASE("settings: a flat name moves to an owner that registered first",
              "[base][settings]") {
  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kTitle, "apu_flat_gain", "0.75"));
    REX_SETTINGS().AddAlias("apu_flat_gain", "audio.gain");
    CHECK(audio.gain.Get() == 0.75);
  });
}

REX_TEST_CASE("a setting cannot take a name that is an alias", "[base][settings]") {
  RunInInit([] {
    AliasNamed named;
    auto refused = REX_SETTINGS().Register(named);
    REQUIRE_FALSE(refused);
    const std::string message = refused.error().GetDescription();
    REQUIRE(message.find("bind.debug") != std::string::npos);
    REQUIRE(message.find("ui.bind.debug") != std::string::npos);

    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REX_SETTINGS().AddAlias("apu.renamed", "audio.gain");
    REQUIRE(REX_SETTINGS().Find("audio.gain"));
  });
}

REX_TEST_CASE("settings: startup only refuses after freeze", "[base][settings]") {
  LifeOwner life;
  HarnessApp app;
  app.configure = [&](rex::SettingsRegistry& settings) -> rex::Result<void> {
    REX_TRY_VOID(settings.Register(life));
    REQUIRE(life.startup.Set(2));
    return rex::Ok();
  };
  app.init = [&]() -> rex::Result<void> {
    REQUIRE(life.startup.IsFrozen());
    REQUIRE_FALSE(life.startup.Set(3));
    REQUIRE(life.startup.Get() == 2);
    REQUIRE(life.live.Set(9));
    return rex::Ok();
  };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE("settings: until launch writes at the title layer", "[base][settings]") {
  RunInInit([] {
    LifeOwner life;
    REQUIRE(REX_SETTINGS().Register(life));
    REQUIRE(life.launch.Set(6));
    REQUIRE(life.launch.GetLayer() == SettingLayer::kTitle);
    REQUIRE(life.live.Set(4));
    REQUIRE(life.live.Get() == 4);
  });
}

REX_TEST_CASE("settings: restart stages the value", "[base][settings]") {
  RunInInit([] {
    LifeOwner life;
    REQUIRE(REX_SETTINGS().Register(life));
    REQUIRE(life.restart.Set(3));
    REQUIRE(life.restart.Get() == 5);
    REQUIRE(life.restart.GetText() == "3");
    REQUIRE(life.restart.IsRestartPending());
    const auto pending = REX_SETTINGS().GetRestartPending();
    REQUIRE(pending.size() == 1);
    REQUIRE(pending[0] == "life.restart");
  });
}

REX_TEST_CASE("settings: lock wins over runtime", "[base][settings]") {
  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(audio.count.Lock(1));
    REQUIRE_FALSE(audio.count.SetText(SettingLayer::kRuntime, "2"));
    REQUIRE_FALSE(audio.count.Reset());
    REQUIRE(audio.count.Get() == 1);
    REQUIRE(audio.count.GetLayer() == SettingLayer::kLock);
  });
}

REX_TEST_CASE("settings: higher layers win", "[base][settings]") {
  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kCommandLine, "audio.count", "30"));
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kFile, "audio.count", "20"));
    REQUIRE(audio.count.Get() == 30);
    REQUIRE_FALSE(audio.count.SetText(SettingLayer::kTitle, "10"));
    REQUIRE(audio.count.SetText(SettingLayer::kRuntime, "40"));
    REQUIRE(audio.count.Get() == 40);
  });
}

REX_TEST_CASE("settings: path template resolves at read", "[base][settings]") {
  RunInInit([] {
    PathOwner paths;
    REQUIRE(REX_SETTINGS().Register(paths));
    REQUIRE(paths.log_root.GetText() == "{tpath.root}/logs");
    REQUIRE(paths.log_root.Get() == std::filesystem::path("/a/logs"));
    REQUIRE(paths.root.Set("/b"));
    REQUIRE(paths.log_root.Get() == std::filesystem::path("/b/logs"));
  });
}

REX_TEST_CASE("settings: owner name does not hide the registry", "[base][settings]") {
  PathOwner paths;
  REQUIRE(paths.NamesRegistry());
  REQUIRE(paths.CountOwned() == 2);
}

REX_TEST_CASE("settings: range, allowed texts and types are checked", "[base][settings]") {
  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE_FALSE(audio.gain.Set(4.5));
    REQUIRE_FALSE(audio.gain.Set(-0.1));
    REQUIRE(audio.gain.Set(4.0));
    REQUIRE_FALSE(audio.mode.Set("medium"));
    REQUIRE(audio.mode.Set("slow"));
    REQUIRE_FALSE(REX_SETTINGS().SetText("audio.count", "twelve"));
    REQUIRE_FALSE(REX_SETTINGS().SetText("audio.flag", "maybe"));
    REQUIRE(REX_SETTINGS().SetText("audio.flag", "true"));
    REQUIRE(audio.flag.Get());
    REQUIRE(REX_SETTINGS().SetText("audio.nothing", "1").error().category ==
            rex::ErrorCategory::kNotFound);
  });
}

REX_TEST_CASE("settings: a change watch runs until it is destroyed", "[base][settings]") {
  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    int calls = 0;
    rex::i32 last = 0;
    {
      auto watch = audio.count.OnChange([&](const rex::i32& value) {
        ++calls;
        last = value;
      });
      REQUIRE(audio.count.Set(2));
      REQUIRE(audio.count.Set(4));
      REQUIRE(calls == 2);
      REQUIRE(last == 4);
    }
    REQUIRE(audio.count.Set(5));
    REQUIRE(calls == 2);
  });
}

REX_TEST_CASE("settings: a write that keeps the value does not call the watch",
              "[base][settings]") {
  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    int calls = 0;
    auto watch = audio.count.OnChange([&](const rex::i32&) { ++calls; });
    REQUIRE(audio.count.Set(3));
    REQUIRE(calls == 0);
    REQUIRE(audio.count.Set(4));
    REQUIRE(calls == 1);
    REQUIRE(audio.count.Set(4));
    REQUIRE(calls == 1);
    REQUIRE(audio.count.Reset());
    REQUIRE(calls == 2);
    REQUIRE(audio.count.Reset());
    REQUIRE(calls == 2);
    REQUIRE(audio.count.SetText(SettingLayer::kFile, "3"));
    REQUIRE(calls == 2);
    REQUIRE(audio.count.GetLayer() == SettingLayer::kFile);
    REQUIRE_FALSE(audio.count.SetText(SettingLayer::kTitle, "5"));
    REQUIRE(audio.count.Get() == 3);
    REQUIRE(calls == 2);
  });
}

REX_TEST_CASE("settings: save writes changed settings and load reads them back",
              "[base][settings]") {
  const auto file = TempFile("rex_settings_save_test.toml");
  RunInInit([&] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(REX_SETTINGS().SetText("audio.count", "12"));
    REQUIRE(REX_SETTINGS().SetText("audio.mode", "slow"));
    REQUIRE(REX_SETTINGS().SetText("audio.gain", "0.75"));
    REQUIRE(REX_SETTINGS().Save(file));
    std::ifstream in(file);
    std::stringstream text;
    text << in.rdbuf();
    REQUIRE(text.str().find("count = 12") != std::string::npos);
    REQUIRE(text.str().find("flag") == std::string::npos);
  });
  AudioOwner audio;
  HarnessApp app;
  app.configure = [&](rex::SettingsRegistry& settings) -> rex::Result<void> {
    REX_TRY_VOID(settings.Register(audio));
    REQUIRE(audio.count.Get() == 3);
    REX_TRY_VOID(settings.Load(file));
    REQUIRE(audio.count.Get() == 12);
    REQUIRE(audio.mode.Get() == "slow");
    REQUIRE(audio.gain.Get() == 0.75);
    return rex::Ok();
  };
  REQUIRE(app.Start());
  app.Finish();
  std::filesystem::remove(file);
}

REX_TEST_CASE("settings: save excludes environment overrides and writes runtime changes",
              "[base][settings]") {
  const auto file = TempFile("rex_settings_layered_save_test.toml");
  RunInInit([&] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kEnvironment, "audio.count", "8"));
    REQUIRE(REX_SETTINGS().Save(file));
    {
      std::ifstream in(file);
      std::stringstream text;
      text << in.rdbuf();
      CHECK(text.str().find("count = 8") == std::string::npos);
    }
    REQUIRE(REX_SETTINGS().SetText("audio.count", "9"));
    REQUIRE(REX_SETTINGS().SetText("audio.gain", "0.5"));
    REQUIRE(REX_SETTINGS().Save(file));
    std::ifstream in(file);
    std::stringstream text;
    text << in.rdbuf();
    CHECK(text.str().find("count =") == std::string::npos);
    CHECK(text.str().find("gain = 0.5") != std::string::npos);
    REQUIRE(REX_SETTINGS().SetText("audio.count", "3"));
    REQUIRE(REX_SETTINGS().Save(file));
    std::ifstream reset_in(file);
    std::stringstream reset_text;
    reset_text << reset_in.rdbuf();
    CHECK(reset_text.str().find("count =") == std::string::npos);
  });
  std::filesystem::remove(file);
}

REX_TEST_CASE("settings: Guide edits of launch overrides are session-only", "[base][settings]") {
  const auto file = TempFile("rex_settings_guide_overrides.toml");
  std::ofstream(file) << "[audio]\ncount = 6\nflag = false\ngain = 1.5\n";
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    REQUIRE(settings.Load(file, SettingLayer::kFile));
    REQUIRE(settings.SetText(SettingLayer::kEnvironment, "audio.count", "8"));
    REQUIRE(settings.SetText(SettingLayer::kCommandLine, "audio.flag", "true"));
    REQUIRE(settings.SetText("audio.count", "11"));
    REQUIRE(settings.SetText("audio.flag", "false"));
    REQUIRE(settings.SetPreference(file, "audio.count", "9"));
    REQUIRE(settings.SetPreference(file, "audio.count", "10"));
    REQUIRE(settings.SetPreference(file, "audio.flag", "false"));
    CHECK(audio.count.Get() == 10);
    CHECK_FALSE(audio.flag.Get());
    REQUIRE(settings.SetPreference(file, "audio.gain", "0.5"));
    const auto saved = ReadSettings(file);
    CHECK(saved.find("count = 6") != std::string::npos);
    CHECK(saved.find("flag = false") != std::string::npos);
    CHECK(saved.find("gain = 0.5") != std::string::npos);
    REQUIRE(settings.Save(file));
    CHECK(ReadSettings(file).find("count = 6") != std::string::npos);
  });
  std::filesystem::remove(file);
}

REX_TEST_CASE("settings: Guide Reset removes preferences and restores title defaults",
              "[base][settings]") {
  const auto file = TempFile("rex_settings_guide_reset.toml");
  const std::string before =
      "# Owner preferences\r\n\"audio.count\" = 8\r\n"
      "legacy_count = 9 # Reset only the value\r\n"
      "audio = { count = 7, unknown = 'keep' }\r\n";
  std::ofstream(file, std::ios::binary) << before;
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    settings.AddAlias("legacy_count", "audio.count");
    REQUIRE(settings.Load(file, SettingLayer::kFile));
    REQUIRE(settings.SetText(SettingLayer::kTitle, "audio.count", "12"));
    REQUIRE(settings.ResetPreference(file, "audio.count"));
    CHECK(audio.count.Get() == 12);
    CHECK(audio.count.GetLayer() == SettingLayer::kTitle);
    const auto saved = ReadSettings(file);
    CHECK(saved.starts_with("# Owner preferences\r\n"));
    CHECK(saved.find("# Reset only the value") != std::string::npos);
    CHECK(saved.find("count") == std::string::npos);
    CHECK(saved.find("unknown") != std::string::npos);
    REQUIRE(settings.Load(file, SettingLayer::kFile));
    CHECK(audio.count.Get() == 12);
    REQUIRE(settings.SetPreference(file, "audio.count", "3"));
    REQUIRE(settings.Save(file));
    CHECK(ReadSettings(file).find("count = 3") != std::string::npos);
  });
  std::filesystem::remove(file);
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    REQUIRE(settings.ResetPreference(file, "audio.count"));
    CHECK_FALSE(std::filesystem::exists(file));
  });
}

REX_TEST_CASE("settings: Save migrates aliases and removes aliases for defaults",
              "[base][settings]") {
  const auto file = TempFile("rex_settings_save_aliases.toml");
  std::ofstream(file) << "\"legacy.flag\" = true\n"
                        "[legacy]\ncount = 9\nunknown = 'keep'\n";
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    settings.AddAlias("legacy.count", "audio.count");
    settings.AddAlias("legacy.flag", "audio.flag");
    REQUIRE(settings.Load(file, SettingLayer::kFile));
    CHECK(audio.count.Get() == 9);
    CHECK(audio.flag.Get());
    REQUIRE(settings.SetText("audio.count", "7"));
    REQUIRE(settings.SetText("audio.flag", "false"));
    REQUIRE(settings.Save(file));
    const auto saved = ReadSettings(file);
    CHECK(saved.find("[legacy]\nunknown =") != std::string::npos);
    CHECK(saved.find("flag") == std::string::npos);
    REQUIRE(settings.Load(file));
    CHECK(audio.count.Get() == 7);
    CHECK_FALSE(audio.flag.Get());
  });
  std::filesystem::remove(file);
}

REX_TEST_CASE("settings: unsigned preferences above the TOML integer limit round trip",
              "[base][settings]") {
  const auto file = TempFile("rex_settings_u64.toml");
  std::filesystem::remove(file);
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    REQUIRE(settings.SetPreference(file, "audio.wide", "9223372036854775807"));
    CHECK(ReadSettings(file).find(" = 9223372036854775807") != std::string::npos);
    REQUIRE(settings.SetPreference(file, "audio.wide", "9223372036854775808"));
    REQUIRE(settings.Load(file));
    CHECK(audio.wide.Get() == (rex::u64{1} << 63));
    REQUIRE(settings.SetText("audio.wide", "18446744073709551615"));
    REQUIRE(settings.Save(file));
    REQUIRE(settings.Load(file));
    CHECK(audio.wide.Get() == std::numeric_limits<rex::u64>::max());
  });
  std::filesystem::remove(file);
}

REX_TEST_CASE("settings: Guide saves preserve unrelated bytes", "[base][settings]") {
  const auto file = TempFile("rex_settings_guide_exact.toml");
  const std::string before =
      "# Owner preferences\r\n[audio] # Section\r\n"
      "gain  =  1.50 # volume\r\ncount = 3 # keep explicit default\r\n"
      "unknown = 'do not touch'\r\n";
  std::ofstream(file, std::ios::binary) << before;
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    REQUIRE(settings.Load(file, SettingLayer::kFile));
    REQUIRE(settings.SetText("audio.count", "9"));
    REQUIRE(settings.SetPreference(file, "audio.gain", "0.5"));
    auto expected = before;
    expected.replace(expected.find("1.50"), 4, "0.5");
    CHECK(ReadSettings(file) == expected);
  });
  std::filesystem::remove(file);
}

#ifndef _WIN32
REX_TEST_CASE("settings: a stale bulk save preserves another process's preferences",
              "[base][settings]") {
  rex::test::TempFolder folder;
  const auto file = folder.path / "shared.toml";
  const auto link = folder.path / "shared-link.toml";
  std::ofstream(file) << "[audio]\ncount = 6\nflag = true\ngain = 1.5\n";
  std::filesystem::create_symlink(file.filename(), link);

  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    REQUIRE(settings.Load(file, SettingLayer::kFile));
    REQUIRE(settings.SetPreference(file, "audio.gain", "0.5"));
    REQUIRE(settings.SetText("audio.wide", "42"));

    const pid_t child = fork();
    if (child == 0) {
      const auto updated = settings.SetPreference(link, "audio.count", "12");
      const auto reset = settings.ResetPreference(link, "audio.flag");
      const auto replaced = settings.SetPreference(link, "audio.gain", "0.75");
      _exit(updated && reset && replaced ? 0 : 1);
    }
    REQUIRE(child > 0);
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);

    REQUIRE(settings.Save(link));
    const auto saved = ReadSettings(file);
    CHECK(saved.find("count = 12") != std::string::npos);
    CHECK(saved.find("flag") == std::string::npos);
    CHECK(saved.find("gain = 0.75") != std::string::npos);
    CHECK(saved.find("wide = 42") != std::string::npos);
    CHECK(std::filesystem::is_symlink(link));

    auto updated = saved;
    updated.replace(updated.find("wide = 42"), 9, "wide = 43");
    std::ofstream(file) << updated;
    REQUIRE(settings.Save(file));
    CHECK(ReadSettings(file) == updated);
  });
}

REX_TEST_CASE("settings: concurrent Guide writers preserve both edits", "[base][settings]") {
  rex::test::TempFolder folder;
  const auto file = folder.path / "shared.toml";
  const auto link = folder.path / "linked.toml";
  // Leave enough work between reading and publishing for unlocked writers to overlap.
  const std::string comment = "#" + std::string(1024 * 1024, 'x') + "\n";
  std::ofstream(file) << comment << "[audio]\ncount = 3\nflag = false\n";
  std::filesystem::create_symlink(file.filename(), link);

  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    int ready[2];
    REQUIRE(pipe(ready) == 0);
    const pid_t child = fork();
    if (child == 0) {
      close(ready[0]);
      const char start = 's';
      if (write(ready[1], &start, 1) != 1)
        _exit(1);
      close(ready[1]);
      const auto result = settings.SetPreference(link, "audio.flag", "true");
      _exit(result ? 0 : 1);
    }
    close(ready[1]);
    char start = 0;
    const auto received = read(ready[0], &start, 1);
    close(ready[0]);
    REQUIRE(child > 0);
    const auto result = settings.SetPreference(file, "audio.count", "12");
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(received == 1);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
    REQUIRE(result);
  });

  CHECK(std::filesystem::is_symlink(link));
  const auto edited = ReadSettings(file);
  REQUIRE(edited.starts_with(comment));
  CHECK(edited.substr(comment.size()) == "[audio]\ncount = 12\nflag = true\n");
}
#endif

REX_TEST_CASE("settings: Guide edits preserve legacy and inline TOML", "[base][settings]") {
  const auto file = TempFile("rex_settings_guide_layouts.toml");
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    settings.AddAlias("volume", "audio.gain");
    const std::string before =
        "\xef\xbb\xbf"
        R"(volume = 1.5 # legacy
audio = { "café" = "音", count = 7 }
)";
    std::ofstream(file, std::ios::binary) << before;
    REQUIRE(settings.Load(file, SettingLayer::kFile));
    REQUIRE(settings.SetPreference(file, "audio.gain", "0.5"));
    REQUIRE(settings.SetPreference(file, "audio.count", "12"));
    REQUIRE(settings.SetPreference(file, "audio.flag", "true"));
    const std::string expected =
        "\xef\xbb\xbf"
        R"(volume = 0.5 # legacy
audio = { "café" = "音", count = 12, flag = true }
)";
    CHECK(ReadSettings(file) == expected);
    REQUIRE(settings.Load(file, SettingLayer::kRuntime));
    CHECK(audio.gain.Get() == 0.5);
    CHECK(audio.count.Get() == 12);
    CHECK(audio.flag.Get());
  });
  std::filesystem::remove(file);
}

REX_TEST_CASE("settings: save preserves invalid TOML for recovery", "[base][settings]") {
  const auto file = TempFile("rex_settings_invalid_save.toml");
  const std::string before = "# Keep for recovery\n[audio\n";
  std::ofstream(file, std::ios::binary) << before;
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    REQUIRE_FALSE(settings.SetPreference(file, "audio.count", "7"));
    CHECK(audio.count.Get() == 3);
    CHECK(audio.count.GetLayer() == SettingLayer::kDefault);
    CHECK(ReadSettings(file) == before);
    REQUIRE_FALSE(settings.Save(file));
    CHECK(ReadSettings(file) == before);
  });
  std::filesystem::remove(file);
}

#ifndef _WIN32
REX_TEST_CASE("settings: short writes preserve the existing file", "[base][settings]") {
  const auto file = TempFile("rex_settings_short_write.toml");
  const std::string before = "[audio]\ncount = 6\n";
  std::ofstream(file, std::ios::binary) << before;
  RunInInit([&] {
    AudioOwner audio;
    auto& settings = REX_SETTINGS();
    REQUIRE(settings.Register(audio));
    REQUIRE(settings.SetText("audio.count", "12"));
    struct rlimit original{};
    REQUIRE(getrlimit(RLIMIT_FSIZE, &original) == 0);
    auto limited = original;
    limited.rlim_cur = 1;
    const auto handler = std::signal(SIGXFSZ, SIG_IGN);
    REQUIRE(handler != SIG_ERR);
    const int limited_ok = setrlimit(RLIMIT_FSIZE, &limited);
    const auto edit = limited_ok == 0 ? settings.SetPreference(file, "audio.count", "7") : rex::Ok();
    const auto saved = limited_ok == 0 ? settings.Save(file) : rex::Ok();
    const int restored = setrlimit(RLIMIT_FSIZE, &original);
    std::signal(SIGXFSZ, handler);
    REQUIRE(limited_ok == 0);
    REQUIRE(restored == 0);
    CHECK_FALSE(edit);
    CHECK(audio.count.Get() == 12);
    REQUIRE_FALSE(saved);
    CHECK(ReadSettings(file) == before);
  });
  std::filesystem::remove(file);
}
#endif

REX_TEST_CASE("settings: save removes a previously persisted no_save setting", "[base][settings]") {
  const auto file = TempFile("rex_settings_no_save_cleanup_test.toml");
  {
    std::ofstream out(file);
    out << "[private]\ntoken = 9\n";
  }
  RunInInit([&] {
    NoSaveOwner owner;
    REQUIRE(REX_SETTINGS().Register(owner));
    REQUIRE(REX_SETTINGS().Save(file));
    std::ifstream in(file);
    std::stringstream text;
    text << in.rdbuf();
    CHECK(text.str().find("token =") == std::string::npos);
    CHECK(text.str().find("private") == std::string::npos);
  });
  std::filesystem::remove(file);
}

REX_TEST_CASE("settings: a duplicate full name is refused and names both owners",
              "[base][settings]") {
  RunInInit([] {
    AudioOwner first;
    AudioOwner second;
    REQUIRE(REX_SETTINGS().Register(first));
    auto result = REX_SETTINGS().Register(second);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().message.find("audio.gain") != std::string::npos);
  });
}

REX_TEST_CASE("settings: a command runs through the registry", "[base][settings]") {
  class WithCommand final : public rex::SettingOwner {
   public:
    WithCommand() : SettingOwner("cmdowner") {}
    REX_COMMAND(echo, "Echoes", [this](std::string_view args) {
      text = std::string(args);
      return rex::Result<void>();
    });
    std::string text;
  };
  RunInInit([] {
    WithCommand owner;
    REQUIRE(REX_SETTINGS().Register(owner));
    REQUIRE(REX_SETTINGS().Run("cmdowner.echo", "hello"));
    REQUIRE(owner.text == "hello");
    REQUIRE_FALSE(REX_SETTINGS().Run("cmdowner.nothing", ""));
  });
}

REX_TEST_CASE("settings: ParseCvarEnvName maps double and single underscore names",
              "[base][settings]") {
  CHECK(rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_UI__WINDOW_MODE") == "ui.window_mode");
  CHECK(rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_UI__SDL__VIDEO_DRIVER") ==
        "ui.sdl.video_driver");
  CHECK(rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_AUDIO_GAIN") == "audio.gain");
  CHECK(rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_UI_WINDOW_MODE") == "ui.window_mode");
  CHECK(!rex::SettingsRegistry::ParseCvarEnvName("REX_AUDIO_GAIN").has_value());
  CHECK(!rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_").has_value());
  CHECK(!rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR___AUDIO").has_value());
  CHECK(!rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_AUDIO__").has_value());
  CHECK(!rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_AUDIO___GAIN").has_value());
  CHECK(!rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR__AUDIO").has_value());
  CHECK(!rex::SettingsRegistry::ParseCvarEnvName("REX_CVAR_AUDIO_").has_value());
}

REX_TEST_CASE("settings: REX_CVAR_* overrides settings and rejects invalid values cleanly",
              "[base][settings]") {
  class NestedOwner final : public rex::SettingOwner {
   public:
    NestedOwner() : SettingOwner("ui.test") {}
    REX_SETTING(std::string, window_mode, "normal", "Mode",
                rex::Allowed("normal", "hidden", "offscreen"));
  };

  rex::platform::SetEnvironmentValue("REX_AUDIO_GAIN", "1.5");
  rex::platform::SetEnvironmentValue("REX_CVAR_AUDIO__GAIN", "2.75");
  rex::platform::SetEnvironmentValue("REX_CVAR_AUDIO_COUNT", "11");
  rex::platform::SetEnvironmentValue("REX_CVAR_AUDIO_MODE", "bogus_invalid_mode");
  rex::platform::SetEnvironmentValue("REX_CVAR_UI__TEST__WINDOW_MODE", "hidden");
  auto cleanup = rex::ScopeGuard([] {
    rex::platform::UnsetEnvironmentValue("REX_AUDIO_GAIN");
    rex::platform::UnsetEnvironmentValue("REX_CVAR_AUDIO__GAIN");
    rex::platform::UnsetEnvironmentValue("REX_CVAR_AUDIO_COUNT");
    rex::platform::UnsetEnvironmentValue("REX_CVAR_AUDIO_MODE");
    rex::platform::UnsetEnvironmentValue("REX_CVAR_UI__TEST__WINDOW_MODE");
  });

  RunInInit([] {
    AudioOwner audio;
    NestedOwner nested;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(REX_SETTINGS().Register(nested));
    // REX_CVAR_AUDIO__GAIN takes precedence over REX_AUDIO_GAIN.
    CHECK(audio.gain.Get() == 2.75);
    CHECK(audio.gain.GetLayer() == SettingLayer::kEnvironment);
    // Single-underscore form works too.
    CHECK(audio.count.Get() == 11);
    CHECK(audio.count.GetLayer() == SettingLayer::kEnvironment);
    // Multi-segment scope with __ maps cleanly.
    CHECK(nested.window_mode.Get() == "hidden");
    CHECK(nested.window_mode.GetLayer() == SettingLayer::kEnvironment);
    // Invalid value is rejected cleanly and default is preserved.
    CHECK(audio.mode.Get() == "fast");
    CHECK(audio.mode.GetLayer() == SettingLayer::kDefault);
  });
}

REX_TEST_CASE("settings: EffectiveConfigSummary reports non-default settings and REX_CVAR overrides",
              "[base][settings]") {
  rex::platform::SetEnvironmentValue("REX_CVAR_AUDIO__GAIN", "3.25");
  auto cleanup = rex::ScopeGuard([] {
    rex::platform::UnsetEnvironmentValue("REX_CVAR_AUDIO__GAIN");
  });

  RunInInit([] {
    AudioOwner audio;
    REQUIRE(REX_SETTINGS().Register(audio));
    REQUIRE(audio.count.Set(9));

    const std::string summary = REX_SETTINGS().EffectiveConfigSummary();
    CHECK(summary.find("Effective config:") != std::string::npos);
    CHECK(summary.find("REX_CVAR_* override(s)") != std::string::npos);
    CHECK(summary.find("audio.gain = 3.25") != std::string::npos);
    CHECK(summary.find("via REX_CVAR_AUDIO__GAIN") != std::string::npos);
    CHECK(summary.find("audio.count = 9") != std::string::npos);
    // Untouched default settings are omitted from the non-default dump.
    CHECK(summary.find("audio.wide =") == std::string::npos);
  });
}
