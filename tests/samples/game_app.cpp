// SPDX-License-Identifier: 0BSD
// A title pack on rex/game_api.h: proves the game API compiles and links against rexapp.
#include <rex/game_api.h>

#if REX_GAME_API_VERSION != 1
#error "this sample follows game API version 1"
#endif

const rex::ppc::PPCImage kPPCImageConfig{};

void rex::RegisterGame(GameApi& api) {
  UseGameManifest(api, "[game]\nname = \"foo\"\nexecutable = \"game:\\\\default.xex\"\n",
                  "sample manifest");
  api.OnConfigurePaths([](GameApp&, PathConfig& paths) {
    if (paths.game_data_root.empty()) paths.game_data_root = "game";
  });
  api.OnPreSetup([](GameApp&, SettingsRegistry&) {});
  api.OnLoadXexImage([](GameApp&, std::string&) {});
  api.OnHoldModuleLaunch([](GameApp&, std::function<void()>) { return false; });
}

REX_GAME_APP("foo", kPPCImageConfig)
