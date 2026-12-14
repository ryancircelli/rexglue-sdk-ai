// SPDX-License-Identifier: 0BSD
/**
 * @file        game_api.h
 * @brief       Game registration: one binary, one title pack, hooks registered
 *              through RegisterGame() instead of the app naming a game. GameApp
 *              is a rex::app::TitleApp that runs those hooks.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

/// Version of the title-pack interface (GameApi hooks, RegisterGame, GameApp).
/// Bump it on any change a title pack must follow; metal360 pins it per SDK.
#define REX_GAME_API_VERSION 2

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <rex/app/title_app.h>
#include <rex/game_info.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/ppc/image.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

namespace rex {

class GameApp;

/// The paths a title may change in OnConfigurePaths. Each field mirrors a setting
/// (title.game_root, app.user_root, title.update_root, app.cache_root, title.metadata_root,
/// app.config_file); a changed field becomes that setting's title default, so the player's
/// config file, the environment and the command line still win.
struct PathConfig {
  std::filesystem::path game_data_root;
  std::filesystem::path user_data_root;
  std::filesystem::path update_data_root;
  std::filesystem::path cache_root;
  std::filesystem::path metadata_root;
  std::filesystem::path config_path;
};

/// What a title registers. Every hook list runs in registration order.
class GameApi {
 public:
  GameInfo& info() { return Game(); }

  /// In App::OnConfigure, before the config file loads.
  void OnConfigurePaths(std::function<void(GameApp&, PathConfig&)> fn) {
    configure_paths_.push_back(std::move(fn));
  }
  /// In App::OnConfigLoaded: config, environment and command line applied, logging not open.
  void OnConfigLoaded(std::function<void(GameApp&)> fn) { config_loaded_.push_back(std::move(fn)); }
  /// At the start of App::OnInit, with the log file open.
  void OnPostInitLogging(std::function<void(GameApp&)> fn) {
    post_init_logging_.push_back(std::move(fn));
  }
  /// In App::OnConfigure, after the manifest's [renderer] and [defaults]: set title defaults
  /// with settings.SetText(SettingLayer::kTitle, name, value).
  void OnPreSetup(std::function<void(GameApp&, SettingsRegistry&)> fn) {
    pre_setup_.push_back(std::move(fn));
  }
  /// In App::OnInit: the guest path of the module to launch ("game:\\default.xex").
  void OnLoadXexImage(std::function<void(GameApp&, std::string&)> fn) {
    load_xex_image_.push_back(std::move(fn));
  }
  /// In TitleApp::OnTitleLaunch: the title is loaded and its main thread not started.
  void OnPostSetup(std::function<void(GameApp&)> fn) { post_setup_.push_back(std::move(fn)); }
  /// At most one title hook may hold the module launch; the first that
  /// returns true owns start().
  void OnHoldModuleLaunch(std::function<bool(GameApp&, std::function<void()>)> fn) {
    hold_module_launch_.push_back(std::move(fn));
  }
  /// In App::OnShutdown.
  void OnShutdown(std::function<void(GameApp&)> fn) { shutdown_.push_back(std::move(fn)); }

  /// Clears all registered hook vectors so no closures outlive a run.
  void Clear() {
    configure_paths_.clear();
    config_loaded_.clear();
    post_init_logging_.clear();
    pre_setup_.clear();
    load_xex_image_.clear();
    post_setup_.clear();
    hold_module_launch_.clear();
    shutdown_.clear();
  }

 private:
  friend class GameApp;
  std::vector<std::function<void(GameApp&, PathConfig&)>> configure_paths_;
  std::vector<std::function<void(GameApp&)>> config_loaded_;
  std::vector<std::function<void(GameApp&)>> post_init_logging_;
  std::vector<std::function<void(GameApp&, SettingsRegistry&)>> pre_setup_;
  std::vector<std::function<void(GameApp&, std::string&)>> load_xex_image_;
  std::vector<std::function<void(GameApp&)>> post_setup_;
  std::vector<std::function<bool(GameApp&, std::function<void()>)>> hold_module_launch_;
  std::vector<std::function<void(GameApp&)>> shutdown_;
};

/// Defined once per binary by the title pack (games/<name>/).
void RegisterGame(GameApi& api);

/// Loads the title manifest compiled in by rexglue_game_manifest() (rex::kGameManifest)
/// into api.info(); a manifest that does not parse stops start-up.
inline void UseGameManifest(GameApi& api, std::string_view toml_text, std::string_view origin) {
  if (std::string error; !LoadGameManifest(toml_text, api.info(), &error)) {
    throw std::runtime_error(std::string(origin) + ": " + error);
  }
}

/// The game-neutral app: runs whatever RegisterGame() registered. REX_GAME_APP names the entry
/// point.
class GameApp : public app::TitleApp {
 public:
  /// Explicitly binds this translation unit's rex::RegisterGame into librexbase so multiple
  /// RTLD_LOCAL game dylibs loaded in the same process never collide on rex::RegisterGame.
  static void BindGameRegistrar() { SetGameRegistrar(&RegisterGame); }

  /// Explicit registrar overload (no link-time dependency on a global rex::RegisterGame symbol).
  GameApp(std::string_view app_name, const ppc::PPCImage& image, GameRegistrarFn registrar)
      : TitleApp(app_name, image), api_(std::make_unique<GameApi>()) {
    ResetGame();
    if (registrar) {
      registrar(*api_);
    } else if (GameRegistrarFn active = GetGameRegistrar()) {
      active(*api_);
    }
  }

  /// Default overload: uses the active SetGameRegistrar() callback if set, else rex::RegisterGame.
  GameApp(std::string_view app_name, const ppc::PPCImage& image)
      : TitleApp(app_name, image), api_(std::make_unique<GameApi>()) {
    ResetGame();
    if (GameRegistrarFn active = GetGameRegistrar()) {
      active(*api_);
    } else {
      RegisterGame(*api_);
    }
  }

  // The accessors title hooks need.
  std::filesystem::path cache_root() const { return REX_PATHS().cache_root.Get(); }
  std::filesystem::path game_data_root() { return Paths().game_root.Get(); }
  kernel::TitleRuntime& runtime() { return GetTitleRuntime(); }
  std::filesystem::path update_data_root() { return Paths().update_root.Get(); }
  std::filesystem::path user_data_root() const { return REX_PATHS().user_root.Get(); }

 protected:
  Result<void> OnConfigure(SettingsRegistry& settings) override {
    REX_TRY_VOID(TitleApp::OnConfigure(settings));
    PathConfig paths = CurrentPaths();
    const PathConfig before = paths;
    // The manifest's local_data_root, when nothing set a game root.
    if (paths.game_data_root.empty() && !Game().local_data_root.empty()) {
      std::filesystem::path root = Game().local_data_root;
      const std::string& text = Game().local_data_root;
      if (text.starts_with("~/")) {
        const char* home = std::getenv("HOME");
        root = home ? std::filesystem::path(home) / text.substr(2) : std::filesystem::path();
      }
      std::error_code ec;
      if (!root.empty() &&
          (std::filesystem::is_directory(root, ec) || std::filesystem::is_regular_file(root, ec))) {
        paths.game_data_root = root;
      }
    }
    for (auto& fn : api_->configure_paths_) fn(*this, paths);
    REX_TRY_VOID(StorePath(Paths().game_root, before.game_data_root, paths.game_data_root));
    REX_TRY_VOID(StorePath(REX_PATHS().user_root, before.user_data_root, paths.user_data_root));
    REX_TRY_VOID(StorePath(Paths().update_root, before.update_data_root, paths.update_data_root));
    REX_TRY_VOID(StorePath(REX_PATHS().cache_root, before.cache_root, paths.cache_root));
    REX_TRY_VOID(StorePath(Paths().metadata_root, before.metadata_root, paths.metadata_root));
    REX_TRY_VOID(StorePath(REX_PATHS().config_file, before.config_path, paths.config_path));

    // The manifest's [renderer] and [defaults], before the title's own hooks.
    if (!ApplyRendererProfile(Game().renderer, settings)) {
      REXLOG_WARN("{}: a renderer setting in the title manifest did not parse", Game().short_name);
    }
    ApplyGameDefaults(Game(), settings);
    for (auto& fn : api_->pre_setup_) fn(*this, settings);
    return Ok();
  }
  void OnConfigLoaded() override {
    TitleApp::OnConfigLoaded();
    for (auto& fn : api_->config_loaded_) fn(*this);
  }
  Result<void> OnInit() override {
    REX_TRY_VOID(TitleApp::OnInit());
    for (auto& fn : api_->post_init_logging_) fn(*this);
    // A [defaults] key that matches no setting is on App's "matched no registered setting" ERROR line.
    // The manifest's game.executable, then the title's hooks, pick the module to launch.
    auto& entry = Paths().entry;
    const std::string current = "game:\\" + entry.Get();
    std::string xex_image = Game().executable.empty() ? current : Game().executable;
    for (auto& fn : api_->load_xex_image_) fn(*this, xex_image);
    if (xex_image != current) {
      std::string_view image = xex_image;
      if (image.starts_with("game:\\") || image.starts_with("game:/")) {
        image.remove_prefix(6);
        REX_TRY_VOID(entry.SetText(SettingLayer::kTitle, image));
      } else {
        REXLOG_WARN("{}: the module to launch must be under game:, not '{}'", Game().short_name,
                    xex_image);
      }
    }
    return Ok();
  }
  Result<void> OnTitleLaunch(kernel::TitleRuntime& title) override {
    REX_TRY_VOID(TitleApp::OnTitleLaunch(title));
    for (auto& fn : api_->post_setup_) fn(*this);
    return Ok();
  }
  bool OnHoldModuleLaunch(std::function<void()> start) override {
    for (auto& fn : api_->hold_module_launch_) {
      if (fn(*this, start)) return true;
    }
    return false;
  }
  void OnShutdown() override {
    for (auto& fn : api_->shutdown_) fn(*this);
    api_->Clear();
    TitleApp::OnShutdown();
  }

 private:
  kernel::TitlePaths& Paths() { return GetTitleRuntime().GetTitlePaths(); }

  PathConfig CurrentPaths() {
    PathConfig paths;
    paths.game_data_root = Paths().game_root.Get();
    paths.user_data_root = REX_PATHS().user_root.Get();
    paths.update_data_root = Paths().update_root.Get();
    paths.cache_root = REX_PATHS().cache_root.Get();
    paths.metadata_root = Paths().metadata_root.Get();
    paths.config_path = REX_PATHS().config_file.Get();
    return paths;
  }

  static Result<void> StorePath(Setting<std::filesystem::path>& setting,
                                const std::filesystem::path& before,
                                const std::filesystem::path& after) {
    if (after == before) return Ok();
    return setting.SetText(SettingLayer::kTitle, after.string());
  }

  std::unique_ptr<GameApi> api_;
};

}  // namespace rex

/// The entry point of a title-pack binary: a GameApp named `AppName` over the codegen's image.
///   REX_GAME_APP("bo2", kPPCImageConfig)
#define REX_GAME_APP(AppName, Image)                             \
  namespace {                                                    \
  class ReXGameApp final : public ::rex::GameApp {               \
   public:                                                       \
    ReXGameApp() : ::rex::GameApp(AppName, Image) {}             \
  };                                                             \
  }                                                              \
  REX_TITLE_APP(ReXGameApp)

/// The entry point of a title-pack dynamic library (iOS multi-game host): binds this dylib's
/// local rex::RegisterGame via SetGameRegistrar so multiple RTLD_LOCAL game dylibs never collide.
#define REX_GAME_DYLIB(AppName, Image)                                         \
  namespace {                                                                  \
  class ReXGameDylibApp final : public ::rex::GameApp {                        \
   public:                                                                     \
    ReXGameDylibApp() : ::rex::GameApp(AppName, Image, &::rex::RegisterGame) {} \
  };                                                                           \
  }                                                                            \
  REX_TITLE_DYLIB(ReXGameDylibApp)
