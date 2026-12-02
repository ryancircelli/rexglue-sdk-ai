// SPDX-License-Identifier: 0BSD
#include <rex/game_info.h>

namespace rex {

GameInfo& Game() {
  static GameInfo info;
  return info;
}

}  // namespace rex
