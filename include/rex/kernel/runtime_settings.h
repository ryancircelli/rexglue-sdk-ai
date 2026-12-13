/**
 * @file        kernel/runtime_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/console_command.h>
#include <rex/launch_request.h>
#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/types.h>

namespace rex::kernel {

class REX_KERNEL_API RuntimeSettings final : public SettingOwner {
 public:
  REX_SETTING(u32, heap_size_mb, 256, "First shim heap segment in MiB", Range{4, 2048},
              kUntilLaunch);
  REX_SETTING(u32, title_memory_mb, 480, "Title memory in MiB, 0 removes the cap", Range{0, 512},
              kUntilLaunch);
  REX_SETTING(bool, writable_code_segments, false, "Load code and read only data writable",
              kUntilLaunch);
  REX_SETTING(bool, protect_zero, true, "The first 64 KiB fault on any access", kUntilLaunch);
  REX_SETTING(bool, protect_on_release, false, "Released memory faults on access", kUntilLaunch);
  REX_SETTING(bool, scribble_heap, false, "Fill new heap memory with a pattern", kUntilLaunch);
  REX_SETTING(bool, ignore_thread_priorities, true, "Ignore guest thread priorities");
  REX_SETTING(bool, ignore_thread_affinities, true, "Ignore guest thread affinities");
  REX_SETTING(std::string, audio_thread_policy, "realtime",
              "How the threads that produce sound (Audio Worker, XMA Decoder and the guest threads "
              "named in audio_guest_threads) are scheduled on macOS: realtime = Mach "
              "time-constraint policy, as Core Audio's own I/O thread; fifo = fixed priority 47 "
              "(SCHED_FIFO); off = the user-interactive QoS class every thread has");
  REX_SETTING(std::string, audio_guest_threads, "",
              "Guest threads to schedule like the host audio threads (audio_thread_policy): name "
              "prefixes, comma separated, matched against the name the game gives the thread. "
              "Empty = none. A title pack may set it (BO2: Sound Mix, the game's mixing thread)");
  REX_SETTING(std::string, patch_library, "",
              "Hot-reloadable patch library (see rex/kernel/patch.h); empty = off", kUntilLaunch);
  REX_SETTING(bool, patch_reload, false,
              "Watch patch_library and swap in a rebuilt one at the next frame boundary",
              kUntilLaunch);
  REX_SETTING(bool, apply_patches, true,
              "Load game patch files (<TITLEID> - name.patch.toml, Xenia Canary format) from the app's "
              "Resources/patches, <user data>/patches and patches_dir",
              kUntilLaunch);
  REX_SETTING(std::string, patches_dir, "", "Extra folder of game patch files", kUntilLaunch);
  REX_SETTING(std::string, mod, "",
              "The mod that is on: a folder name in <user data>/mods whose files replace the game's own "
              "(read when the game next loads them). Empty = none");
  REX_SETTING(bool, ffmpeg_verbose, false, "Log FFmpeg messages for XMA decoding");
  REX_SETTING(u32, terminate_timeout_ms, 2000, "Time Unload waits for guest threads to exit",
              Range{0, 60000});
  REX_COMMAND(relaunch,
              "Restart the current executable (with incoming launch data) at the next guest safe point",
              [](std::string_view) -> Result<void> {
                QueueRelaunch();
                return {};
              });

  RuntimeSettings();
};

}  // namespace rex::kernel
