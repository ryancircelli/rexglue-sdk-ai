// SPDX-License-Identifier: 0BSD
// Title manifest [defaults]: title-layer defaults, old key names, unknown keys.
#include "rex_test.h"

#include <string>
#include <vector>

#include <rex/game_info.h>
#include <rex/kernel/kernel_settings.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "base/app_harness.h"

namespace {

using rex::SettingLayer;
using rex::test::RunInInit;

class ManifestOwner final : public rex::SettingOwner {
 public:
  ManifestOwner() : SettingOwner("manifest_test") {}
  REX_SETTING(rex::i32, count, 1, "Count");
};

}  // namespace

REX_TEST_CASE("game manifest: offline_user_count sets the local profile count",
              "[app][game_defaults]") {
  RunInInit([] {
    // The kernel module registers its settings when the harness loads it; register a copy if not.
    rex::kernel::KernelSettings kernel;
    if (!REX_SETTINGS().Find("kernel.local_profile_count")) {
      REQUIRE(REX_SETTINGS().Register(kernel));
    }
    rex::GameInfo info;
    std::string error;
    REQUIRE(rex::LoadGameManifest("[defaults]\noffline_user_count = 3\n", info, &error));
    CHECK(rex::ApplyGameDefaults(info, REX_SETTINGS()) == 1);
    auto setting = REX_SETTINGS().Find("kernel.local_profile_count");
    REQUIRE(setting);
    CHECK((*setting)->GetText() == "3");
    CHECK((*setting)->GetLayer() == SettingLayer::kTitle);
    CHECK(rex::UnknownGameDefaults(info, REX_SETTINGS()).empty());
  });
}

REX_TEST_CASE("game manifest: unknown default keys are not counted", "[app][game_defaults]") {
  RunInInit([] {
    rex::GameInfo info;
    REQUIRE(rex::LoadGameManifest("[defaults]\nno_such_setting_xyz = 1\n", info));
    CHECK(rex::ApplyGameDefaults(info, REX_SETTINGS()) == 0);
    CHECK(rex::UnknownGameDefaults(info, REX_SETTINGS()) ==
          std::vector<std::string>{"no_such_setting_xyz"});
  });
}

REX_TEST_CASE("game manifest: the config file wins over a title default", "[app][game_defaults]") {
  RunInInit([] {
    ManifestOwner owner;
    REQUIRE(REX_SETTINGS().Register(owner));
    REQUIRE(REX_SETTINGS().SetText(SettingLayer::kFile, "manifest_test.count", "7"));
    rex::GameInfo info;
    REQUIRE(rex::LoadGameManifest("[defaults]\n\"manifest_test.count\" = 3\n", info));
    CHECK(rex::ApplyGameDefaults(info, REX_SETTINGS()) == 1);
    CHECK(owner.count.Get() == 7);
  });
}

REX_TEST_CASE("game manifest: renderer settings become title defaults", "[app][game_defaults]") {
  rex::GameInfo info;
  std::string error;
  REQUIRE(rex::LoadGameManifest(
      "[game]\nname = \"t\"\nexecutable = \"game:\\\\t.xex\"\ntitle_ids = [\"415608C3\"]\n"
      "[renderer]\nquirks = [\"q\"]\n[renderer.settings]\nvulkan_x = 1\n",
      info, &error));
  CHECK(info.short_name == "t");
  CHECK(info.executable == "game:\\t.xex");
  CHECK(info.title_ids == std::vector<uint32_t>{0x415608C3});
  CHECK(info.renderer.quirks == std::vector<std::string>{"q"});
  REQUIRE(info.renderer.settings.size() == 1);
  CHECK_FALSE(rex::LoadGameManifest("[renderer.settings]\nnot_gpu = 1\n", info, &error));
}

TEST_CASE("Manifest launch modules name the package's other executables", "[app][manifest]") {
  rex::GameInfo info;
  std::string error;
  REQUIRE(rex::LoadGameManifest(
      "[game]\nname = \"bo1\"\nexecutable = \"game:\\\\default.xex\"\n\n"
      "[[launch_modules]]\nfile = \"default_mp.xex\"\nbinary = \"bo1_mp\"\n",
      info, &error));
  REQUIRE(info.launch_modules.size() == 1);
  CHECK(info.launch_modules[0].first == "default_mp.xex");
  CHECK(info.launch_modules[0].second == "bo1_mp");
  rex::GameInfo bad;
  CHECK_FALSE(rex::LoadGameManifest("[[launch_modules]]\nfile = \"default_mp.xex\"\n", bad, &error));
}

TEST_CASE("game manifest declares editable Guide settings", "[app][manifest][guide]") {
  rex::GameInfo info;
  std::string error;
  REQUIRE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"Example\"\ndescription = \"Page description\"\n"
      "[[guide.pages.settings]]\nlabel = \"Enabled\"\ncvar = \"demo.enabled\"\ntype = \"toggle\"\n"
      "[[guide.pages.settings]]\nlabel = \"Mode\"\ncvar = \"demo.mode\"\ntype = \"choice\"\n"
      "choices = [\"fast\", \"accurate\"]\nlabels = [\"Fast\", \"Accurate\"]\n",
      info, &error));
  REQUIRE(info.guide_pages.size() == 1);
  CHECK(info.guide_pages[0].title == "Example");
  REQUIRE(info.guide_pages[0].settings.size() == 2);
  CHECK(info.guide_pages[0].settings[0].type == "toggle");
  CHECK(info.guide_pages[0].settings[0].cvar == "demo.enabled");
  CHECK(info.guide_pages[0].settings[1].choices == std::vector<std::string>{"fast", "accurate"});
  CHECK(info.guide_pages[0].settings[1].labels == std::vector<std::string>{"Fast", "Accurate"});
  CHECK(info.guide_pages[0].settings[0].labels.empty());

  rex::GameInfo invalid;
  CHECK_FALSE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"Example\"\n[[guide.pages.settings]]\n"
      "label = \"Mode\"\ncvar = \"demo.mode\"\ntype = \"choice\"\n",
      invalid, &error));
  CHECK_FALSE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"Example\"\n[[guide.pages.settings]]\n"
      "label = \"Mode\"\ncvar = \"demo.mode\"\ntype = \"choice\"\n"
      "choices = [\"a\", \"b\"]\nlabels = [\"A\"]\n",
      invalid, &error));
}

TEST_CASE("game manifest declares a Guide preset row", "[app][manifest][guide]") {
  rex::GameInfo info;
  std::string error;
  REQUIRE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"Example\"\n[[guide.pages.settings]]\nlabel = \"Preset\"\ntype = \"preset\"\n"
      "labels = [\"Low\", \"High\"]\n"
      "presets = [{ \"demo.b\" = \"off\", \"demo.a\" = \"1\" }, { \"demo.a\" = \"4\", \"demo.b\" = \"default\" }]\n",
      info, &error));
  const auto& row = info.guide_pages[0].settings[0];
  CHECK(row.labels == std::vector<std::string>{"Low", "High"});
  REQUIRE(row.presets.size() == 2);
  using Bundle = std::vector<std::pair<std::string, std::string>>;
  CHECK(row.presets[0] == Bundle{{"demo.a", "1"}, {"demo.b", "off"}});
  CHECK(row.presets[1] == Bundle{{"demo.a", "4"}, {"demo.b", "default"}});

  rex::GameInfo invalid;
  // bundles naming different settings, and a label without its bundle
  CHECK_FALSE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"E\"\n[[guide.pages.settings]]\nlabel = \"P\"\ntype = \"preset\"\n"
      "labels = [\"A\", \"B\"]\npresets = [{ \"demo.a\" = \"1\" }, { \"demo.b\" = \"1\" }]\n",
      invalid, &error));
  CHECK_FALSE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"E\"\n[[guide.pages.settings]]\nlabel = \"P\"\ntype = \"preset\"\n"
      "labels = [\"A\", \"B\"]\npresets = [{ \"demo.a\" = \"1\" }]\n",
      invalid, &error));
}

TEST_CASE("game manifest declares a Guide action row", "[app][manifest][guide]") {
  rex::GameInfo info;
  std::string error;
  REQUIRE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"Example\"\n[[guide.pages.settings]]\n"
      "label = \"Restart\"\ntype = \"action\"\ncommand = \"runtime.relaunch\"\n"
      "description = \"Restart the current executable.\"\n",
      info, &error));
  REQUIRE(info.guide_pages.size() == 1);
  REQUIRE(info.guide_pages[0].settings.size() == 1);
  const auto& row = info.guide_pages[0].settings[0];
  CHECK(row.label == "Restart");
  CHECK(row.type == "action");
  CHECK(row.command == "runtime.relaunch");
  CHECK(row.cvar.empty());

  rex::GameInfo invalid;
  CHECK_FALSE(rex::LoadGameManifest(
      "[[guide.pages]]\ntitle = \"Example\"\n[[guide.pages.settings]]\n"
      "label = \"Restart\"\ntype = \"action\"\n",
      invalid, &error));
}

namespace {
class PluginOwner final : public rex::SettingOwner {
 public:
  PluginOwner() : SettingOwner("gpu.metal") {}
  REX_SETTING(std::string, shader_constants, std::string(), "Metal option");
  REX_SETTING(std::string, gpu_allow_invalid_fetch_constants, std::string(), "Port gpu_ option");
};
}  // namespace

REX_TEST_CASE("game manifest: flat GPU plugin defaults wait for the plugin's gpu.metal settings",
              "[app][game_defaults]") {
  RunInInit([] {
    rex::GameInfo info;
    REQUIRE(rex::LoadGameManifest(
        "[defaults]\nmetal_shader_constants = \"ps A 1 2 0.5\"\ngpu_allow_invalid_fetch_constants = true\n", info));
    rex::ApplyGameDefaults(info, REX_SETTINGS());
    // The GPU plugin loads after the defaults: it adds its flat-name aliases, then registers.
    REX_SETTINGS().AddAlias("metal_shader_constants", "gpu.metal.shader_constants");
    REX_SETTINGS().AddAlias("gpu_allow_invalid_fetch_constants",
                            "gpu.metal.gpu_allow_invalid_fetch_constants");
    PluginOwner plugin;
    REQUIRE(REX_SETTINGS().Register(plugin));
    CHECK(rex::UnknownGameDefaults(info, REX_SETTINGS()).empty());
    CHECK(plugin.shader_constants.Get() == "ps A 1 2 0.5");
    CHECK(plugin.gpu_allow_invalid_fetch_constants.Get() == "true");
  });
}
