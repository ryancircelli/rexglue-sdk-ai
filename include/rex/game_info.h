// SPDX-License-Identifier: 0BSD
/**
 * @file        game_info.h
 * @brief       Facts about the running title that SDK code reads without
 *              naming a game. Titles fill them in RegisterGame()
 *              (rex/game_api.h), usually by loading their manifest
 *              (LoadGameManifest below).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/platform.h>

namespace rex {

class GameApi;
class SettingsRegistry;

/// Function signature for per-title registration (void rex::RegisterGame(rex::GameApi&)).
using GameRegistrarFn = void (*)(GameApi&);

/// Facts about the running title that SDK code needs without naming it.
/// Defaults are the values the SDK used before titles registered themselves.
// How the title sets up the GPU backends ([renderer] in its manifest).
struct RendererProfile {
  // Backend workarounds the title needs, by name (reserved for future capability profiles).
  std::vector<std::string> quirks;
  // Backend settings (metal_*, vulkan_*, d3d12_*, gpu_*, ...) whose default the title
  // replaces; config files, the environment and the command line still win.
  std::vector<std::pair<std::string, std::string>> settings;
};

/// A Guide row declared by a package. Values are setting values; choice labels
/// currently use those same strings so manifests remain portable and simple.
struct GuideSetting {
  std::string label;
  std::string cvar;
  std::string type;
  std::vector<std::string> choices;
  std::vector<std::string> labels;  // shown instead of the choice values; empty = show the values
  std::string description;
  // type "preset": one bundle per choice, each naming the same settings (setting name, value). The row shows the
  // bundle every listed setting currently matches, or "Custom"; picking a bundle sets them all.
  std::vector<std::vector<std::pair<std::string, std::string>>> presets;
  // type "action": console command invoked via REX_SETTINGS().Run(command, "") when selected.
  std::string command;
};

struct GuidePageInfo {
  std::string title;
  std::string description;
  // Dynamic package supplied list. The source is resolved by a registered list provider.
  std::string type = "settings";
  std::string source;
  std::vector<GuideSetting> settings;
};

/// A guest value a package exposes as the setting guest.<name> ([[guest.variables]] in the manifest). While the
/// setting holds a value the core keeps that value in guest memory every frame; empty or "default" leaves the
/// game's own value (restored once when the player goes back to it).
struct GuestVariableInfo {
  std::string name;
  std::string type;          // f32, i32, u32, u8 (u8 also takes on/off/true/false)
  uint32_t address = 0;      // the value's address, or with `pointer` an offset added to the pointer
  uint32_t pointer = 0;      // optional: address of a 32-bit guest pointer to the block holding the value
  uint64_t module_hash = 0;  // optional: only while this module (patch-file hash) is loaded
  std::string description;
};

struct GameInfo {
  /// Short id: config file stem, Switch folder (sdmc:/switch/<short_name>).
  std::string short_name = "rex";
  /// Title ids the build runs (the first is the main one). Empty: any.
  std::vector<uint32_t> title_ids;
  /// Guest path of the module to launch ("game:\\default.xex"). Empty: the
  /// SDK's default.
  std::string executable;
  /// Folder beside the executable that holds the disc files.
  std::string data_root = "game";
  /// Development fallback for the disc files ("~/Games/Xbox360/<name>/disc"):
  /// used when no --game_data_root is given and the folder exists. Empty: none.
  std::string local_data_root;
  /// Shader library file beside the executable (and its .spvidx index).
  std::string shader_pack;
  /// Pipeline list read at start-up (beside the executable or in the bundle).
  std::string pipeline_list;
  /// Settings whose compiled-in default the title replaces, as title defaults: the
  /// player's config, the environment and the command line still win.
  std::vector<std::pair<std::string, std::string>> default_cvars;
  /// Other title executables of the package, each recompiled into its own binary beside this one:
  /// (guest file name such as "default_mp.xex", binary name such as "bo1_mp"). XamLoaderLaunchTitle of
  /// one of them ends this process and starts that binary with the launch data (manifest [[launch_modules]]).
  std::vector<std::pair<std::string, std::string>> launch_modules;
  RendererProfile renderer;
  /// Optional per-title Guide pages, from [guide] in the game manifest.
  std::vector<GuidePageInfo> guide_pages;
  /// Guest values exposed as settings, from [[guest.variables]] in the game manifest.
  std::vector<GuestVariableInfo> guest_variables;
  /// First guest port the title's system link uses; the online relay carries
  /// three ports from here (the last one is the SDK's side channel).
  uint16_t first_link_port = 1000;
};

/// The process-wide title facts, set by RegisterGame() before setup. One instance for the
/// process, owned by rexbase.
REX_BASE_API GameInfo& Game();

/// Resets the process-wide GameInfo singleton back to default values between in-process runs.
REX_BASE_API void ResetGame();

/// Sets or queries the active title registrar callback for multi-dylib in-process isolation
/// (prevents rex::RegisterGame symbol collisions across RTLD_LOCAL game dylibs).
REX_BASE_API void SetGameRegistrar(GameRegistrarFn fn);
REX_BASE_API GameRegistrarFn GetGameRegistrar();

/// Reads a title manifest (TOML) into `info`. Keys:
///   [game] name, title_ids = ["415608C3"], executable, data_root,
///          shader_pack, pipeline_list, first_link_port
///   [defaults] cvar = value  (strings, booleans or numbers)
///   [[guide.pages]] title, description; [[guide.pages.settings]] label,
///     cvar, type (toggle or choice), choices (choice only), description
///   [[guest.variables]] name, type, address, pointer, module_hash, description
/// Keys a manifest leaves out keep their current value. Returns false and
/// fills `error` on a syntax error or a key of the wrong type.
REX_APP_API bool LoadGameManifest(std::string_view toml_text, GameInfo& info,
                                  std::string* error = nullptr);

/// Manifest [defaults] key to setting name, for keys older than the setting's current name
/// (offline_user_count is local_profile_count).
REX_APP_API std::string_view CanonicalDefaultName(std::string_view key);

/// Applies `info.default_cvars` as title defaults (SettingLayer::kTitle): the player's config
/// file, the environment and the command line still win. Old flat names resolve through the
/// settings aliases. A key naming no setting yet is kept for a setting registered later (a GPU
/// plugin's) and not counted. Returns the number of keys that named a known setting.
REX_APP_API int ApplyGameDefaults(const GameInfo& info, SettingsRegistry& settings);
REX_APP_API int ApplyGameDefaults(const GameInfo& info);

/// The [defaults] keys that still name no setting once every module registered its own.
REX_APP_API std::vector<std::string> UnknownGameDefaults(const GameInfo& info,
                                                         SettingsRegistry& settings);

/// Makes the renderer profile's settings title defaults of the
/// backend settings, including those of a GPU plugin registered later. Returns false when a value
/// does not parse.
REX_APP_API bool ApplyRendererProfile(const RendererProfile& profile, SettingsRegistry& settings);
REX_APP_API bool ApplyRendererProfile(const RendererProfile& profile);

}  // namespace rex
