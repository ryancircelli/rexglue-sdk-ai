/**
 * @file        ppc/vm/runner/vm_runner.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// ppc-vm-runner: the desktop front end of rex_ios_run_title_vm (arguments in
// rex/ppc/vm/vm_title.h). It runs headless for 20 s unless told otherwise; --vm-live keeps the
// window, GPU, audio and input.
//
//   ppc-vm-runner --vm-game=<folder or .m360> [--vm-home=<dir>] [--vm-seconds=20] [--vm-count]
//                 [--vm-scan] [--vm-gpu] [--vm-live] [--vm-report=<file>] [app options]

#include <rex/ppc/vm/vm_title.h>

#include <cstdio>
#include <string_view>
#include <vector>

int main(int argc, char** argv) {
  bool live = false, game = false, home = false, seconds = false;
  std::vector<char*> args;
  for (int i = 0; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--vm-live") {
      live = true;
      continue;
    }
    game |= a.starts_with("--vm-game=") || a.starts_with("--game_data_root");
    home |= a.starts_with("--vm-home=");
    seconds |= a.starts_with("--vm-seconds=");
    args.push_back(argv[i]);
  }
  if (!game) {
    std::fprintf(stderr,
                 "usage: ppc-vm-runner --vm-game=<folder or .m360> [--vm-home=<dir>] "
                 "[--vm-seconds=N] [--vm-count] [--vm-scan] [--vm-gpu] [--vm-live] "
                 "[--vm-report=<file>] [app options]\n");
    return 2;
  }
  char headless[] = "--vm-headless", default_home[] = "--vm-home=ppc-vm-runner-home",
       default_seconds[] = "--vm-seconds=20";
  if (!live)
    args.push_back(headless);
  if (!home)
    args.push_back(default_home);
  if (!seconds)
    args.push_back(default_seconds);
  args.push_back(nullptr);
  return rex_ios_run_title_vm(static_cast<int>(args.size()) - 1, args.data());
}
