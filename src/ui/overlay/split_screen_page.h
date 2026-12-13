// SPDX-License-Identifier: 0BSD
// Guide > System > Split Screen: one-shot Launch N Copies / Return to Solo actions and the saved audio choice
// (rex/split_screen.h does the work once the app has shut down).
#pragma once

#include <filesystem>
#include <functional>
#include <vector>

#include <rex/split_screen.h>
#include <rex/ui/guide.h>

namespace rex::ui {

struct SplitScreenPageHooks {
  std::function<void()> quit;                                     // closes the Guide and shuts the app down
  split_screen::PortProbe port_free = split_screen::UdpPortFree;  // checked before a launch is accepted
  split_screen::Role role = split_screen::Role::kSolo;
  std::filesystem::path session;  // REX_SPLIT_SCREEN_SESSION of a running group
  int copy_index = -1;            // REX_INSTANCE
  int copy_count = -1;            // REX_INSTANCE_COUNT

  // This process's role and copy numbers, from its environment.
  static SplitScreenPageHooks FromProcess(std::function<void()> quit);
};

std::vector<guide::Item> SplitScreenItems(const SplitScreenPageHooks& hooks);
guide::Page SplitScreenPage(const SplitScreenPageHooks& hooks);

}  // namespace rex::ui
