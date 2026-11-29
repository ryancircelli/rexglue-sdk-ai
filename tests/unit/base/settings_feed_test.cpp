/**
 * @file        tests/unit/base/settings_feed_test.cpp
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
#include <optional>
#include <string>
#include <vector>

#include <rex/platform/process.h>
#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "base/app_harness.h"

namespace {

using rex::SettingLayer;
using rex::test::HarnessApp;

class EnvironmentValue {
 public:
  EnvironmentValue(std::string name, std::string_view value) : name_(std::move(name)) {
    saved_ = rex::platform::GetEnvironmentValue(name_);
    rex::platform::SetEnvironmentValue(name_, value);
  }
  ~EnvironmentValue() {
    if (saved_) {
      rex::platform::SetEnvironmentValue(name_, *saved_);
    } else {
      rex::platform::UnsetEnvironmentValue(name_);
    }
  }

  EnvironmentValue(const EnvironmentValue&) = delete;
  EnvironmentValue& operator=(const EnvironmentValue&) = delete;

 private:
  std::string name_;
  std::optional<std::string> saved_;
};

std::string WriteFile(const HarnessApp& app, std::string_view text) {
  const auto path = app.folder / "feed.toml";
  std::ofstream(path, std::ios::binary) << text;
  return "--config_file=" + path.string();
}

}  // namespace

REX_TEST_CASE("file value reaches a setting", "[base][settings_feed]") {
  HarnessApp app;
  app.init = [&]() -> rex::Result<void> {
    CHECK(REX_LOGGER().level.Get() == "debug");
    CHECK(REX_LOGGER().level.GetLayer() == SettingLayer::kFile);
    CHECK(REX_SETTINGS().Find("clock.no_scaling").value()->GetText() == "true");
    return rex::Ok();
  };
  const auto arg = WriteFile(app, "[log]\nlevel = \"debug\"\n\n[clock]\nno_scaling = true\n");
  REQUIRE(app.Start({arg}));
  app.Finish();
}

REX_TEST_CASE("a nested file table reaches a setting", "[base][settings_feed]") {
  HarnessApp app;
  app.init = []() -> rex::Result<void> {
    auto found = REX_SETTINGS().Find("log.categories.core");
    REQUIRE(found);
    CHECK(found.value()->GetText() == "warn");
    return rex::Ok();
  };
  const auto arg = WriteFile(app, "[log.categories]\ncore = \"warn\"\n");
  REQUIRE(app.Start({arg}));
  app.Finish();
}

REX_TEST_CASE("command line beats environment beats file", "[base][settings_feed]") {
  HarnessApp app;
  const EnvironmentValue env("REX_LOG_LEVEL", "warn");
  app.init = []() -> rex::Result<void> {
    CHECK(REX_LOGGER().level.Get() == "error");
    CHECK(REX_LOGGER().level.GetLayer() == SettingLayer::kCommandLine);
    return rex::Ok();
  };
  const auto arg = WriteFile(app, "[log]\nlevel = \"debug\"\n");
  REQUIRE(app.Start({arg, "--log.level=error"}));
  app.Finish();
}

REX_TEST_CASE("environment beats file", "[base][settings_feed]") {
  HarnessApp app;
  const EnvironmentValue env("REX_LOG_LEVEL", "warn");
  app.init = []() -> rex::Result<void> {
    CHECK(REX_LOGGER().level.Get() == "warn");
    CHECK(REX_LOGGER().level.GetLayer() == SettingLayer::kEnvironment);
    return rex::Ok();
  };
  const auto arg = WriteFile(app, "[log]\nlevel = \"debug\"\n");
  REQUIRE(app.Start({arg}));
  app.Finish();
}

REX_TEST_CASE("a setting on the command line is not an unknown option", "[base][settings_feed]") {
  HarnessApp app;
  app.init = []() -> rex::Result<void> {
    CHECK(REX_SETTINGS().Find("log.categories.core").value()->GetText() == "error");
    CHECK_FALSE(REX_LOGGER().color.Get());
    return rex::Ok();
  };
  REQUIRE(app.Start({"--log.categories.core=error", "--no-log.color"}));
  app.Finish();
}

REX_TEST_CASE("a config file key holding an array fails Init naming the key and the file",
              "[base][settings_feed]") {
  HarnessApp app;
  const auto arg = WriteFile(app, "[log]\ncategories = [1, 2]\n");
  auto started = app.Start({arg});
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("key 'log.categories' is an array") != std::string::npos);
  CHECK(started.error().message.find("feed.toml") != std::string::npos);
  CHECK(app.Finish() == 1);
}

REX_TEST_CASE("a no flag on a setting that is not a bool fails Init", "[base][settings_feed]") {
  HarnessApp app;
  auto started = app.Start({"--no-log.level"});
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("--no-log.level needs a bool setting") != std::string::npos);
  CHECK(app.Finish() == 1);
}

REX_TEST_CASE("a refused setting value fails Init", "[base][settings_feed]") {
  HarnessApp app;
  auto started = app.Start({"--log.level=loud"});
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("loud") != std::string::npos);
  CHECK(app.Finish() == 1);
}

REX_TEST_CASE("unknown name reported once", "[base][settings_feed]") {
  HarnessApp app;
  const auto arg = WriteFile(
      app, "[nope]\nname = 1\n\n[log]\nlevel = \"debug\"\n\n[clock]\nno_scaling = true\n");
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REQUIRE(app.Start({arg}));
  app.Finish();
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> lines;
  sink.CopySince(0, lines);
  int unknown = 0;
  int known = 0;
  for (const auto& line : lines) {
    if (line.text.find("matched no registered setting") == std::string::npos) {
      continue;
    }
    unknown += line.text.find("nope.name") != std::string::npos;
    known += line.text.find("log.level") != std::string::npos ||
             line.text.find("clock.no_scaling") != std::string::npos;
  }
  CHECK(unknown == 1);
  CHECK(known == 0);
}

REX_TEST_CASE("every source's unknown names are on one ERROR line", "[base][settings_feed]") {
  HarnessApp app;
  const auto arg = WriteFile(app, "[nope]\nfile_name = 1\n\n[log]\nlevel = \"debug\"\n");
  EnvironmentValue typo("REX_LOG_NOPE_LEVEL", "1");          // a registered scope, no such setting
  EnvironmentValue known("REX_LOG_LEVEL", "debug");          // a setting
  EnvironmentValue other("REX_NOT_A_SCOPE_THING", "1");      // no registered scope: not a setting
  EnvironmentValue trace("REX_GPU_TRACE_FRAME", "0");        // read directly by the GPU trace trigger
  app.configure = [](rex::SettingsRegistry& settings) -> rex::Result<void> {
    REX_TRY_VOID(settings.SetText(SettingLayer::kTitle, "nope.title_name", "1"));
    REX_TRY_VOID(settings.SetText(SettingLayer::kTitle, "nope_flat_alias", "1"));
    settings.AddAlias("nope_flat_alias", "log.level");  // moved: not unknown
    return rex::Ok();
  };
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REQUIRE(app.Start({arg}));
  app.Finish();
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> lines;
  sink.CopySince(0, lines);
  std::vector<std::string> errors;
  for (const auto& line : lines) {
    if (line.text.find("matched no registered setting") != std::string::npos) {
      CHECK(line.level == rex::log::Level::kError);
      errors.push_back(line.text);
    }
  }
  REQUIRE(errors.size() == 1);
  const std::string& error = errors[0];
  CHECK(error.find("nope.file_name (Config)") != std::string::npos);
  CHECK(error.find("nope.title_name (Title)") != std::string::npos);
  CHECK(error.find("REX_LOG_NOPE_LEVEL (Environment)") != std::string::npos);
  CHECK(error.find("REX_LOG_LEVEL") == std::string::npos);
  CHECK(error.find("REX_NOT_A_SCOPE") == std::string::npos);
  CHECK(error.find("REX_GPU_TRACE") == std::string::npos);
  CHECK(error.find("nope_flat_alias") == std::string::npos);
  CHECK(error.find("log.level") == std::string::npos);
}
