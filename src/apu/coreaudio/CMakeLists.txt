# SPDX-License-Identifier: BSD-3-Clause
# Native CoreAudio output: DefaultOutput on macOS, RemoteIO on iOS.
add_library(rexapu-coreaudio SHARED coreaudio_audio_driver.mm coreaudio_audio_system.cpp)
add_library(rex::apu-coreaudio ALIAS rexapu-coreaudio)
rexglue_link_host_allocator(rexapu-coreaudio)
set_target_properties(
  rexapu-coreaudio
  PROPERTIES EXPORT_NAME apu-coreaudio
             CXX_VISIBILITY_PRESET hidden
             OBJCXX_VISIBILITY_PRESET hidden
             VISIBILITY_INLINES_HIDDEN ON
)
rexglue_add_version_resource(rexapu-coreaudio DESCRIPTION "ReXGlue CoreAudio output")
target_include_directories(rexapu-coreaudio PRIVATE ${REXGLUE_ROOT}/src)
target_link_libraries(rexapu-coreaudio PRIVATE rexbase "-framework AudioToolbox")
if (IOS)
  target_link_libraries(rexapu-coreaudio PRIVATE "-framework AVFoundation" "-framework Foundation")
else ()
  target_link_libraries(rexapu-coreaudio PRIVATE "-framework CoreAudio")
endif ()
