// SPDX-License-Identifier: 0BSD
#include <rex/game_info.h>

#include <atomic>

namespace rex {

namespace {
std::atomic<GameRegistrarFn> g_game_registrar{nullptr};
}  // namespace

GameInfo& Game() {
  static GameInfo info;
  return info;
}

void ResetGame() {
  Game() = GameInfo{};
}

void SetGameRegistrar(GameRegistrarFn fn) {
  g_game_registrar.store(fn, std::memory_order_release);
}

GameRegistrarFn GetGameRegistrar() {
  return g_game_registrar.load(std::memory_order_acquire);
}

}  // namespace rex
