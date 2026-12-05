# PROVENANCE

This branch (`metal360-v0.11`) is the rexglue-sdk that metal360 pins. It starts from upstream
rexglue-sdk v0.11.0 (`a3e1d82678ca20d68d4837a8e9ee4652ff073745`) and carries only code that is either
upstream's, Ryan Circelli's, or re-implemented in a clean room from behaviour specs. It carries no code first
written by Alvaro Pena for the bo2-360-nx SDK fork (GPL), and none of that fork's Nintendo Switch layer.

It was made by porting the `metal360` branch (upstream v0.10.0 `c94f5ebdcb3c9d1a460ca48e04f9758448f8d518`
plus our commits, up to `f822bff6`) onto v0.11.0; see "Rebase onto v0.11.0" at the end. The sections up to
"Other notes" describe how the `metal360` branch itself was built and use v0.10 paths.

## How it was built
1. Every file of the old trunk `sdk/` (bo2-360-nx `f5cf20c3`) was classified by who changed it since the
   fork point against c94: upstream only, ours only, ours new, his only, his new, or both.
2. Our history was replayed onto c94, one commit per trunk commit, keeping original author, date and message,
   but only for files that are upstream or ours alone. Two upstream commits the trunk had taken were
   cherry-picked from upstream itself (ee20900e, bd833a2a).
3. Files that mixed our hunks with his code were rebuilt as the c94 file plus our hunks only (commit
   "Port our changes in files that also carry code not on this branch"). Where one of our hunks needed his
   code, the needed behaviour was written as a spec without his code, and a separate implementer that never
   saw his code wrote it from the spec (see "Clean-room re-implementations").
4. Files he deleted from upstream are restored to their c94 contents.

## Counts (old trunk sdk/ vs c94)
| Class | Files | On this branch |
|---|---|---|
| identical to c94 | 814 | as c94 |
| new files, ours | 208 | ours, history replayed |
| c94 files changed only by us | 52 | c94 + our commits |
| c94 files changed by us and by him | 42 | c94 + our hunks (below) |
| c94 files changed only by him | 66 | c94 (his changes excluded) |
| c94 files he deleted | 347 | restored as c94 |
| c94 test lists he deleted that we changed | 2 | c94 + our test entries |
| files he added (Switch layer and others) | 53 | excluded |
| files he added that we later changed | 5 | excluded |

## Excluded: files he added
- `README.upstream.md`
- `cmake/rexglue_switch.cmake`
- `include/rex/audio/switch/switch_audio_system.h`
- `include/rex/input/switch/npad_sources.h`
- `include/rex/input/switch/switch_input_driver.h`
- `include/rex/input/user_queries.h`
- `include/rex/kernel/xam/text_input.h`
- `include/rex/system/join_code.h`
- `include/rex/system/online_link.h`
- `include/rex/system/online_relay.h`
- `include/rex/system/relay_wire.h`
- `include/rex/system/xam/profile_paths.h`
- `include/rex/ui/surface_switch.h`
- `include/rex/ui/switch_apm.h`
- `include/rex/ui/switch_imgui_input.h`
- `include/rex/ui/switch_saltynx.h`
- `include/rex/ui/switch_sysclk.h`
- `include/rex/ui/vulkan/functions/instance_nn_vi_surface.inc`
- `include/rex/ui/window_switch.h`
- `include/rex/ui/windowed_app_context_switch.h`
- `src/audio/switch/switch_audio_system.cpp`
- `src/core/copyable_file_sink.h`
- `src/core/dynlib_switch.cpp`
- `src/core/exception_handler_switch.cpp`
- `src/core/fiber_switch.cpp`
- `src/core/guest_memory_switch.cpp`
- `src/core/guest_memory_switch.h`
- `src/core/mapped_memory_switch.cpp`
- `src/core/memory_switch.cpp`
- `src/core/resume_ctx.h`
- `src/core/rex_decode.h`
- `src/core/switch_libc_supplement.c`
- `src/core/threading_switch.cpp`
- `src/core/threading_switch.h`
- `src/input/switch/switch_input_driver.cpp`
- `src/system/online_net.h`
- `src/ui/runtime_switch.cpp`
- `src/ui/switch_apm.cpp`
- `src/ui/switch_crash_hooks.c`
- `src/ui/switch_elf_stubs.c`
- `src/ui/switch_perf.cpp`
- `src/ui/switch_saltynx.cpp`
- `src/ui/switch_sysclk.cpp`
- `src/ui/window_switch.cpp`
- `src/ui/windowed_app_context_switch.cpp`
- `src/ui/windowed_app_main_switch.cpp`
- `switch_compat/endian.h`
- `switch_compat/netinet/ip.h`
- `thirdparty/FFmpeg/config.h`
- `thirdparty/FFmpeg/config_bo2zm_wmv3.h`
- `thirdparty/FFmpeg/config_switch_aarch64.h`
- `thirdparty/FFmpeg/libavcodec/fft_template.c`
- `thirdparty/FFmpeg/libavcodec/mdct_template.c`

## Excluded: files he added that we later changed
- `src/core/seh_switch.cpp`
- `src/system/online_link.cpp`
- `src/system/online_relay.cpp`
- `src/ui/switch_core3.cpp`
- `thirdparty/FFmpeg/config_bo2zm_vp8.h`

## Kept as c94: files only he changed
- `include/rex/audio/audio_system.h`
- `include/rex/audio/sdl/sdl_audio_driver.h`
- `include/rex/audio/xma/context.h`
- `include/rex/filesystem/devices/host_path_device.h`
- `include/rex/filesystem/devices/host_path_entry.h`
- `include/rex/filesystem/devices/host_path_file.h`
- `include/rex/filesystem/devices/stfs_xbox.h`
- `include/rex/filesystem/file.h`
- `include/rex/graphics/primitive_processor.h`
- `include/rex/logging/api.h`
- `include/rex/logging/types.h`
- `include/rex/memory/utils.h`
- `include/rex/platform.h`
- `include/rex/platform/dynlib.h`
- `include/rex/rex_app.h`
- `include/rex/system/kernel_state.h`
- `include/rex/system/xam/content_manager.h`
- `include/rex/system/xam/user_profile.h`
- `include/rex/system/xfile.h`
- `include/rex/system/xsocket.h`
- `include/rex/thread/fiber.h`
- `include/rex/ui/overlay/debug_overlay.h`
- `include/rex/ui/overlay/settings_overlay.h`
- `include/rex/ui/presenter.h`
- `include/rex/ui/renderdoc_api.h`
- `include/rex/ui/surface.h`
- `include/rex/ui/vulkan/api.h`
- `include/rex/ui/vulkan/device.h`
- `include/rex/ui/vulkan/instance.h`
- `include/rex/ui/vulkan/presenter.h`
- `resources/templates/init/rexglue_cmake.inja`
- `src/audio/CMakeLists.txt`
- `src/audio/xma_decoder.cpp`
- `src/core/clock_posix.cpp`
- `src/core/logging.cpp`
- `src/core/socket_posix.cpp`
- `src/core/timer_queue.cpp`
- `src/filesystem/devices/host_path_device.cpp`
- `src/filesystem/devices/host_path_entry.cpp`
- `src/filesystem/virtual_file_system.cpp`
- `src/graphics/pipeline/shader/interpreter.cpp`
- `src/graphics/primitive_processor.cpp`
- `src/graphics/vulkan/primitive_processor.cpp`
- `src/graphics/vulkan/render_target_cache.cpp`
- `src/graphics/vulkan/texture_cache.cpp`
- `src/kernel/xam/apps/xgi_app.cpp`
- `src/kernel/xam/apps/xmp_app.cpp`
- `src/kernel/xam/xam_net.cpp`
- `src/kernel/xam/xam_party.cpp`
- `src/kernel/xboxkrnl/xboxkrnl_audio.cpp`
- `src/kernel/xboxkrnl/xboxkrnl_audio_xma.cpp`
- `src/kernel/xboxkrnl/xboxkrnl_io.cpp`
- `src/system/gpu_plugin_loader.cpp`
- `src/system/mmio_handler.cpp`
- `src/system/util/object_table.cpp`
- `src/ui/CMakeLists.txt`
- `src/ui/imgui_drawer.cpp`
- `src/ui/overlay/debug_overlay.cpp`
- `src/ui/overlay/settings_overlay.cpp`
- `src/ui/presenter.cpp`
- `src/ui/renderdoc_api.cpp`
- `src/ui/vulkan/vulkan_device.cpp`
- `src/ui/vulkan/vulkan_instance.cpp`
- `src/ui/vulkan/vulkan_presenter.cpp`
- `thirdparty/CMakeLists.txt`
- `thirdparty/ffmpeg-overlay/codec_list.c`

## Files with both authors' changes
- `CMakeLists.txt`: c94 + our hunks
- `README.md`: c94 unchanged (our hunks only touched code not on this branch)
- `cmake/rexglue_helpers.cmake`: c94 + our hunks
- `include/rex/codegen/config.h`: c94 + our hunks
- `include/rex/graphics/command_processor.h`: c94 + our hunks
- `include/rex/input/input_system.h`: c94 + our hunks
- `include/rex/platform/fpscr.h`: c94 + our hunks
- `resources/templates/codegen/pch_h.inja`: c94 + our hunks
- `src/audio/audio_system.cpp`: c94 + our hunks
- `src/audio/sdl/sdl_audio_driver.cpp`: c94 + our hunks
- `src/audio/xma_context.cpp`: c94 unchanged (our hunks only touched code not on this branch)
- `src/codegen/builders/builder_context.h`: c94 + our hunks
- `src/codegen/builders/context.cpp`: c94 + our hunks
- `src/codegen/builders/control_flow.cpp`: c94 + our hunks
- `src/codegen/builders/vector.cpp`: c94 + our hunks
- `src/codegen/codegen_writer.cpp`: c94 + our hunks
- `src/codegen/config.cpp`: c94 + our hunks
- `src/core/CMakeLists.txt`: c94 + our hunks
- `src/core/clock.cpp`: c94 unchanged (our hunks only touched code not on this branch)
- `src/core/filesystem_posix.cpp`: c94 + our hunks
- `src/core/threading_posix.cpp`: c94 + our hunks
- `src/filesystem/devices/host_path_file.cpp`: c94 unchanged (our hunks only touched code not on this branch)
- `src/graphics/CMakeLists.txt`: c94 + our hunks
- `src/graphics/command_processor.cpp`: c94 + our hunks
- `src/graphics/vulkan/command_processor.cpp`: c94 + our hunks
- `src/graphics/vulkan/pipeline_cache.cpp`: c94 + our hunks
- `src/graphics/vulkan/shared_memory.cpp`: c94 + our hunks
- `src/input/CMakeLists.txt`: c94 + our hunks
- `src/input/input_system.cpp`: c94 + our hunks
- `src/kernel/xam/xam_content.cpp`: c94 unchanged (our hunks only touched code not on this branch)
- `src/kernel/xam/xam_input.cpp`: c94 + our hunks
- `src/kernel/xam/xam_ui.cpp`: c94 + our hunks
- `src/kernel/xam/xam_user.cpp`: c94 + our hunks
- `src/system/CMakeLists.txt`: c94 + our hunks
- `src/system/kernel_state.cpp`: c94 + our hunks
- `src/system/xam/content_manager.cpp`: c94 unchanged (our hunks only touched code not on this branch)
- `src/system/xam/user_profile.cpp`: c94 + our hunks
- `src/system/xmemory.cpp`: c94 + our hunks
- `src/system/xobject.cpp`: c94 + our hunks
- `src/system/xsocket.cpp`: c94 unchanged (our hunks only touched code not on this branch)
- `src/system/xthread.cpp`: c94 + our hunks
- `src/ui/rex_app.cpp`: c94 + our hunks

## Clean-room re-implementations
Written from behaviour specs by an implementer that never read his code, the old trunk, or Xenia sources.
| Behaviour | Commit | Files |
|---|---|---|
| ReXApp OnConfigLoaded / OnHoldModuleLaunch hooks (used by `include/rex/game_api.h`) | 6e169d02 | `include/rex/rex_app.h`, `src/ui/rex_app.cpp` |
| Named guest threads join the audio scheduling class (`audio_guest_threads`) | f8ece32f | `include/rex/system/xthread.h`, `src/system/xthread.cpp`, `include/rex/thread_audio.h`, `tests/unit/core/thread_audio_names_test.cpp` |
| Four local offline profiles (`local_profile_count`, `local_profile_N_name`) | b8701a84 | `src/system/kernel_state.cpp`, `src/system/xam/content_manager.cpp`, `src/system/xam/user_profile.cpp`, `src/kernel/xam/xam_user.cpp`, `tests/unit/system/user_profile_name_test.cpp` |
| XAM user queries for players 2-4 | 9828e809 | `src/kernel/xam/xam_user.cpp` |
| System Link between copies on one Mac (`REX_INSTANCE`), minimal guest/host socket address translation | b8f9a8af | `include/rex/system/system_link.h`, `src/system/system_link.cpp`, `src/system/xsocket.cpp`, `include/rex/system/xsocket.h`, `src/kernel/xam/xam_net.cpp`, CMake lists, `tests/unit/system/system_link_test.cpp` |
| `rex::CurrentLogFile()` (path of the open log file) | 3e7a6e29 | `include/rex/logging/api.h`, `src/core/logging.cpp`, `tests/unit/core/current_log_file_test.cpp` |
| Rename of a signed-in profile (`UserProfile::set_name`) | 057b1b51 | `include/rex/system/xam/user_profile.h`, `src/system/xam/user_profile.cpp`, `tests/unit/system/user_profile_name_test.cpp` |
| Hide settings from the in-game menu (`rex::ui::HideSettingsInMenu`) | 666c5c96 | `include/rex/ui/overlay/hidden_settings.h` (new), `src/ui/overlay/hidden_settings.cpp` (new), `src/ui/overlay/settings_overlay.cpp`, `tests/unit/ui/settings_hidden_test.cpp` |
| Vulkan device capability fields used by games (Vulkan 1.2/1.3 features, `VK_EXT_external_memory_host`) | 4b724eb7 | `include/rex/ui/vulkan/device.h`, `src/ui/vulkan/vulkan_device.cpp` |
| Manifest default `offline_user_count` accepted as `local_profile_count`; unknown defaults warn | a517144f | `src/core/game_manifest.cpp`, `tests/unit/core/game_defaults_test.cpp` |
| `XamPartyGetUserList` writes an empty list when there is no party | 84ab88b1 | `src/kernel/xam/xam_party.cpp` |
| System Link session create fills the host session info and nonce; session leave and QoS listen succeed | be4e2268 | `src/kernel/xam/apps/xgi_app.cpp`, `src/kernel/xam/xam_net.cpp`, `include/rex/kernel/xam/session_info.h` (new), `tests/unit/kernel/session_info_test.cpp` |

Specs written but not implemented (only needed if a game shows the gap): System Link across Macs, XMA decode
continuity across input buffers, real flush of file buffers, input enumeration rate limit and thread safety,
and internet play (join codes, relay, UPnP), which BO2 uses only for online lobbies. Internet play was
implemented later from that spec; see "Since the rebase".

## Other notes
- The Metal backend's `sdk-metal.patch` had context lines from his code in two hunks; fab3f318 rewrote that
  context against the c94 sources. His extra check in `PrimitiveProcessor::MemoryInvalidationCallback` (skip
  an entry still being converted) is therefore not on this branch.
- His `REXGLUE_OUTPUT_DIR` build option is not on this branch; library outputs stay in the build tree.

## Rebase onto v0.11.0
`metal360` was replayed onto v0.11.0 one commit at a time, keeping each commit's author, date and message.
Inputs were only that branch, upstream history, and the clean-room specs; nothing was taken from the
bo2-360-nx trees. Where v0.11 moved or rewrote the code a commit touched, the behaviour was ported onto the
v0.11 code and the commit message gained a "Ported to v0.11:" paragraph naming the new places. No upstream
v0.11 change was reverted.

### Dropped: v0.11 already has the change
| Our commit | Upstream equivalent in v0.11 |
|---|---|
| d60ac262 fix(ppc): read the FPSCR rounding mode back correctly on arm64 | e007b1d6 |
| bca0be24 feat(codegen): add sync fences for sync, lwsync, and eieio | bd833a2a (same commit) |
| 56cf621f Read the SPIR-V texture exponent bias from fetch constant dword 3 | 71275d34 |
| 2d88da99 srad/sraw set CA from the sign when every bit shifts out | 02a002f8 |
| 841c7f5f fctid/fctidz saturate at exactly 2^63 | c9f19382 |
| 6a419eb7 mtmsrd writes only the EE and RI bits | e5b48481 |
| 59826fcf fctiw/fctiwz give INT_MIN for NaN | 80c6aba8 |
| b0fadf8a fix(xam): compare content results against X_ERROR_SUCCESS | ee20900e (same change) |
| 1e46bed0 read 64-bit export arguments whole | 48eafbbc |
| 8471bef5 take guest size arguments as 32-bit | 99745357 (crt replaced by the shim registry, sizes are u32) |
| 510f198b never trust a handle stash that names another object's body | ac825b74 and the object table rewrite (no handle stash in guest bodies) |
| ee2b78a9 cvar aliases | the v0.11 settings registry has aliases (`SettingsRegistry::AddAlias`); the BO2 names belong to the title pack |
| cf525712 chrono test: link rex::core | the test moved into v0.11's `unit_tests` |
| ca53a31f tests: build the unit and ppc suites on Apple silicon; ae8847d2 depfile test escapes | v0.11 builds and passes both suites on Apple silicon without them |

### Squashed
| Into | What was squashed |
|---|---|
| d818798c (f8ece32f, audio guest threads) | 86cfca2e's threading changes: `SetThreadAudioPriority`, user-interactive QoS for every thread, signal block before a thread ends, Audio Worker and XMA Decoder threads in the audio class |
| 569bd383 game_api on TitleApp | a517144f (manifest `offline_user_count` alias and unknown-default warning) |

### 86cfca2e split by area
86cfca2e ("Port our changes in files that also carry code not on this branch") touched 35 files that v0.11
moved or rewrote. Its parts are now separate commits with its author and date: c25b42d9 (codegen fallback for
unresolved conditional branch targets), 86bfca4e (XAM privileges and user queries), 6140e186
(`rexglue_game_manifest()`), c5d6293d (MoltenVK strip primitive restart); the threading part is in d818798c.
Dropped because v0.11 already does it: MoltenVK ICD path, storage file reopened at offset 0, `_Exit` on a
title data error (v0.11 ends the title), access-violation log throttle (v0.11 reports through the crash
reporter), decorated shared library names (`DynamicLibrary::LoadNamed`), profile save logs, `config_file`
cvar (`app.config_file`), `XN_SYS_INPUTDEVICESCHANGED` broadcast, finished-thread check before
`pthread_kill`, title self-exit through the window close path. Not ported: see below.

### Re-ported onto moved code
Every commit whose message has a "Ported to v0.11:" paragraph, among them the clean-room ones:
| Original | On this branch | Where it lives now |
|---|---|---|
| 6e169d02 hooks | 0648a9a2 | `App::OnConfigLoaded`, `TitleApp::OnHoldModuleLaunch` (`include/rex/app/`) |
| f8ece32f audio guest threads | d818798c | `runtime.audio_guest_threads`, `src/kernel/kernel_thread.cpp`, `tests/unit/base/thread_audio_names_test.cpp` |
| b8701a84 four offline profiles | 8d4774cc | `kernel.local_profile_count`, `src/xam/xam_state.cpp`, `tests/unit/xam/user_profile_name_test.cpp` |
| 9828e809 users 2-4 | 0d837780 | `src/xam/xam_user.cpp` |
| b8f9a8af System Link | f0461065 | `src/xam/system_link.{h,cpp}`, `src/xam/socket_object.cpp`, `src/xam/xam_net.cpp`, `tests/unit/xam/system_link_test.cpp` |
| 4d555b6f/962ccd37 pad ownership across copies (behaviour only, written fresh) | multi-instance-pads | `hid.instance_pads`, `PadIdentity::path`, `src/hid/pad_claims.cpp`, `src/hid/input_system.cpp` KeepClaimedPads, `tests/unit/hid/pad_claims_test.cpp` |
| 3e7a6e29 CurrentLogFile | ee0ceebf | `<rex/logging/logger.h>`, `src/base/logger.cpp` |
| 057b1b51 profile rename | 3857f6dc | `UserProfile::SetName` in `include/rex/xam/user_profile.h` |
| 666c5c96 HideSettingsInMenu | 87e8efe4 | `include/rex/ui/hidden_settings.h` |
| 4b724eb7 Vulkan capabilities | 8c6ff174 | `src/gpu/xenos/host/vulkan/vulkan_device.{h,cpp}` |
| 84ab88b1 XamPartyGetUserList | dbaae45e | `src/xam/xam_party.cpp` |
| be4e2268 session info | 50423425 | `src/xam/session_info.{h,cpp}`, `src/xam/app/xgi_app.cpp`, `src/xam/xam_net.cpp` |
| a6161294, e1e009b2, 30a36089, 219bf820, 4e42bfd2 game_api | replayed, then 569bd383 | `GameApp` is now a `rex::app::TitleApp`; `src/app/game_manifest.cpp` |

### Carried, not built
v0.11 replaced the subsystems the Metal backend, the GPU trace/replay tools, the split-screen input stack and
the codegen self-check headers plugged into. They are kept unbuilt under `carried/v0.10/` (see its README) so
their history stays on the branch until each is ported.

### Not ported
- Metal backend, frame-dump `PrepareForHardExit`, swap hook, GPU trace/replay and `rex-gputest` (carried).
  The Metal backend and swap hook were ported later; see "Since the rebase".
- Split-screen input stack (pad slots, ownership, Steam detection, state log, scripted pads, `rex-padtest`) and
  86cfca2e's input system hunks (carried).
- Vulkan shared-memory upload hoisting (67fffb83) and background storage pipeline creation (dd91ca68).
- Codegen self-checks: reference twins, ABI poison checks, inlined save/restore helpers (9a70838f, 86cfca2e).
- `guest_fake_cpu_start`: v0.11 no longer hands round-robin CPU numbers to new guest threads.
- Audio callback timing and mix level diagnostics (86cfca2e).
- His `REXGLUE_OUTPUT_DIR` option stays off this branch, as before.

## Since the rebase
Branch `metal360-v0.11-clean` replays the v0.11 work after the rebase (from 382e374c) without the BO2 glue.
An earlier branch (`metal360-v0.11-finish-ip`) carried the BO2 and core game glue under `port-glue/bo2` and
`port-glue/core` for a few commits before deleting it; that glue is fork code and now lives only in the
bo2-360-nx fork (branch `metal360-v0.11-glue`). None of those commits are on this branch.

- **Metal backend ported.** `src/gpu/xenos/metal` builds and links on v0.11 as the `rexgpu-xenos-metal`
  plugin, keeping its own patched copy of the old graphics sources under `rex::gpu::v10`. Its sources are
  the same XeniOS (BSD-3) and Fable II Recomp for macOS (MIT) code listed above, with notices in
  `src/gpu/xenos/metal/licenses`. The unbuilt duplicate of `sdk-metal.patch` under `port/` now carries the
  fab3f318 rewrite too, so no copy of the patch keeps his context lines. Swap hook, precise vblank worker,
  write-watch invalidation, guest-output readback and the frame dump were added by Ryan Circelli.
- **Internet play removed.** The internet-play layer (74ef29cc, c7e6894d, 5d337084, 69564a20: join codes,
  relay wire, STUN/MQTT workers, UPnP, cross-machine System Link, text input) used names and structure that
  follow the GPL BO2 port, so it is not on this line. It is kept unchanged on the private branch
  `internet-play-gpl-derived`. System Link between copies on one Mac (f0461065) stays.
- **NFSMW glue and the v0.11 gate scripts removed.** `port-glue/nfsmw` and `scripts/gate` were the hand-built
  route before metal360; the NFSMW package and the gates now live in metal360 (`packages/nfsmw`,
  `harness/gates`), which derives the missing function bounds on each build.
- **Other additions** (scripted pad driver, audio mute, launch data, macOS timed waits) are Ryan
  Circelli's.

A script checks every commit from 382e374c to the branch tip: no commit touches one of his files or the BO2
glue paths, adds a file identical to one of them, or adds a line of theirs that is not already in v0.11,
Xenia or XeniOS. 61 generic lines (namespace names, signatures, standard strings) were reviewed and allowed.

## Fork fixes ported (2026-11-24)

Commits from the bo2-360-nx fork's SDK (11-13 to 11-23) were hand-ported onto v0.11 on branch
metal360-v0.11-fork-fixes; each message ends "ported from bo2-360-nx <hash>". All are Ryan Circelli's. Nothing
first written by Alvaro Pena was copied: the Guide overlay's integration with the input system and UI system was
written fresh against v0.11.

### API 2 dependency portability correction

The clean branch accidentally recorded its 15 upstream submodules as local absolute symlinks.
Restore each gitlink at the exact commit from upstream v0.11 release `ebac1cf0`;
no third-party source is copied or modified. VMA remains the separately pinned addition.
- `FFmpeg`: `0604b464c7cb4ebc94940cf1f324a3b26b87717c`
- `catch2`: `88abf9bf325c798c33f54f6b9220ef885b267f4f`
- `cli11`: `bfffd37e1f804ca4fae1caae106935791696b6a9`
- `excrypt`: `088094585aee1694cdeef9a9330d29d14aef9203`
- `glslang`: `f4f1d8a352ca1908943aea2ad8c54b39b4879080`
- `imgui`: `6d910d5487d11ca567b61c7824b0c78c569d62f0`
- `inja`: `7d1b4600b68595085a949743331c2e5673f511ea`
- `libmspack`: `305907723a4e7ab2018e58040059ffb5e77db837`
- `sdl3`: `147a8ee32dbf9ac02f3794964490687b6bbda1bc`
- `simde`: `71fd833d9666141edcd1d3c109a80e228303d8d7`
- `spdlog`: `79524ddd08a4ec981b7fea76afd08ee05f83755d`
- `tlsf`: `deff9ab509341f264addbd3c8ada533678591905`
- `tomlplusplus`: `30172438cee64926dc41fdd9c11fb3ba5b2ba9de`
- `tracy`: `05cceee0df3b8d7c6fa87e9638af311dbabc63cb`
- `xxHash`: `e626a72bc2321cd320e953a0ccf1584cad60f363`

## Fork fixes gated (2026-11-27)

The branch was built with Metal on and run in real games before it became metal360-v0.11-clean. Fixes made while
gating (all Ryan Circelli's): the v0.11 namespace and link fixes for the prebuilt-shader port; a start-minimized
window no longer goes full screen or un-minimizes (SDL driver, env lookup through old setting names, and the
Metal test control's background mode); the Metal test control and the pad script `guide` button, ported from
metal360-port-gfx-ui; tests updated for v0.11. Gates passed: BO2 and Need for Speed Most Wanted gate scripts,
Guide gate, timed A/B against the previous clean tip (+1.8%, no loss). Not run: PPC instruction tests (the PPC
assembler does not run on macOS), a live command (the live session passes a Metal cvar on the command line, which
this app rejects as unknown because the plugin registers it after parsing), Forza Horizon (no glue yet).

## Public-readiness audit (2026-11-27)

The line check above was run per commit against his files. A later check compared every line of his two commits
(4bab074a, dd189961) that appears in no upstream rexglue tag or main against every blob on this branch. It found
his code that had arrived by porting "fork fixes" whose fork version was his, not Ryan's:

- Removed: 375493c6 (Metal port primitive processor: reset-index cache clear and in-flight conversion
  invalidation), b0da56d3 (shader interpreter packed-component shift), 3f8902c8 (Metal port read-pointer publish).
  The upstream part of 375493c6 (invalidate entries ending inside the written range, rexglue 30eaa073) is kept.
- Removed: the unused sdk-metal patch series (only `sdk-metal-resolve-uint.patch` is applied); its context lines
  held his fork's sources.
- Removed: internet play (`src/xam/online_link.cpp`, `online_relay.cpp`, `online_net.h`, `system_link_socket.*`,
  the `xam_ui.cpp` text input, `include/rex/xam/{join_code,relay_wire,online_link,online_relay,text_input}.h`). Its
  internal names matched his implementation one for one. Kept on the private branch `internet-play-gpl-derived`.
- Rewritten clean-room (from the symptom reports, the hardware register description and upstream
  xenia-canary/rexglue only; neither his code nor the removed commits were read): the Metal port primitive
  processor drops a conversion the guest wrote to mid-way and keys cached conversions on the reset index; the
  shader interpreter shifts unsigned packed vertex components to their offset; the Metal command processor writes
  the read pointer back every RB_BLKSZ block.
- Guard: `tools/provenance/gplcheck.py` checks every file at a revision against hashes of his lines (lines also
  found in upstream rexglue, xenia-canary, XeniOS or Fable II Recomp for macOS are not counted) and fails on any
  hit not in the reviewed allowlist of generic lines.
- This branch's history still contains his code (the commits above, 149be3df, the 11-10 mac-port merges). Publish a
  squashed tree, not this history.
