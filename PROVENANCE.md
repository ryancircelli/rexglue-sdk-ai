# PROVENANCE

This branch (`metal360`) is the rexglue-sdk that metal360 pins. It starts from upstream
rexglue-sdk `c94f5ebdcb3c9d1a460ca48e04f9758448f8d518` and carries only code that is either upstream's,
Ryan Circelli's, or re-implemented in a clean room from behaviour specs. It carries no code first written
by Alvaro Pena for the bo2-360-nx SDK fork (GPL), and none of that fork's Nintendo Switch layer.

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
and internet play (join codes, relay, UPnP), which BO2 uses only for online lobbies.

## Other notes
- The Metal backend's `sdk-metal.patch` had context lines from his code in two hunks; fab3f318 rewrote that
  context against the c94 sources. His extra check in `PrimitiveProcessor::MemoryInvalidationCallback` (skip
  an entry still being converted) is therefore not on this branch.
- His `REXGLUE_OUTPUT_DIR` build option is not on this branch; library outputs stay in the build tree.
