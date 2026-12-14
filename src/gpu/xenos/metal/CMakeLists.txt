# SPDX-License-Identifier: BSD-3-Clause
# Native Metal Xenos driver for Apple Silicon.

if(NOT APPLE OR NOT (CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" OR "arm64" IN_LIST CMAKE_OSX_ARCHITECTURES))
  message(FATAL_ERROR "REXGLUE_USE_METAL requires Apple Silicon (macOS or iOS arm64)")
endif()

enable_language(OBJCXX)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
include(FetchContent)

set(_metal_dir ${CMAKE_CURRENT_SOURCE_DIR})
set(_metal_work ${CMAKE_CURRENT_BINARY_DIR})
set(_metal_deps ${_metal_work}/deps)
set(_metal_gen ${_metal_work}/generated)

file(READ ${_metal_dir}/dependencies.json _metal_pins)
string(JSON _metal_pin_count LENGTH "${_metal_pins}")
math(EXPR _metal_pin_last "${_metal_pin_count} - 1")
foreach(_i RANGE ${_metal_pin_last})
  string(JSON _name GET "${_metal_pins}" ${_i} name)
  string(JSON _url GET "${_metal_pins}" ${_i} url)
  string(JSON _sha GET "${_metal_pins}" ${_i} sha256)
  string(MAKE_C_IDENTIFIER "rexgpu_metal_${_name}" _fc_name)
  FetchContent_Declare(${_fc_name}
    URL ${_url}
    URL_HASH SHA256=${_sha}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_DIR ${_metal_deps}/${_name}
    SOURCE_SUBDIR rexglue-populate-only
  )
  FetchContent_MakeAvailable(${_fc_name})
endforeach()

set(_msc ${_metal_deps}/metal-shader-converter)
set(_xenios ${_metal_deps}/xenios-source)

file(MAKE_DIRECTORY ${_metal_deps}/third_party)
foreach(_name metal-cpp metal-shader-converter)
  if(NOT EXISTS ${_metal_deps}/third_party/${_name})
    file(CREATE_LINK ../${_name} ${_metal_deps}/third_party/${_name} SYMBOLIC)
  endif()
endforeach()

file(GLOB _metal_helper_wrappers CONFIGURE_DEPENDS ${_metal_dir}/shaders/*)
set(_metal_helpers_stamp ${_metal_gen}/helpers.stamp)
if(IOS)
  if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
    set(_metal_helper_platform "ios-sim")
  else()
    set(_metal_helper_platform "ios")
  endif()
else()
  set(_metal_helper_platform "macos")
endif()
add_custom_command(
  OUTPUT ${_metal_helpers_stamp}
  COMMAND ${Python3_EXECUTABLE} -I ${_metal_dir}/tools/compile_metal_helpers.py
          ${_xenios} ${_metal_gen} 8 ${_metal_helper_platform}
  COMMAND ${CMAKE_COMMAND} -E touch ${_metal_helpers_stamp}
  DEPENDS ${_metal_dir}/tools/compile_metal_helpers.py ${_metal_helper_wrappers}
  COMMENT "rexgpu-xenos-metal: compiling built-in Metal helper shaders (${_metal_helper_platform})"
  VERBATIM
)
add_custom_target(rexgpu-metal-helpers DEPENDS ${_metal_helpers_stamp})

file(MAKE_DIRECTORY ${_metal_gen}/include/fmt)
foreach(_h format chrono ostream core)
  set(_fmt_hdr ${_metal_gen}/include/fmt/${_h}.h)
  if(NOT EXISTS ${_fmt_hdr})
    file(WRITE ${_fmt_hdr} "#include <spdlog/fmt/bundled/${_h}.h>\n")
  endif()
endforeach()

include(${_metal_dir}/sources.cmake)
rexgpu_xenos_library(rexgpu-xenos-metal gpu-xenos-metal
  "ReXGlue Xenos GPU emulation on Metal" ${REXGPU_METAL_SOURCES} metal_flags.cpp)
add_dependencies(rexgpu-xenos-metal rexgpu-metal-helpers)

# GPU frame capture is always built in (Report a Glitch records the next frame with it; nothing is written unless
# a capture is armed through REX_GPU_TRACE_*), and so is offline replay: rex_gpu_trace_replay (replay_api.h) drives
# the same command processor for rexgpu-replay (tools/gputest/replay).
target_sources(rexgpu-xenos-metal PRIVATE
  ${_metal_dir}/port/rex/graphics/trace/trace_writer.cpp
  ${_metal_dir}/port/rex/graphics/trace/frame_capture.cpp
  ${_metal_dir}/port/rex/graphics/trace/frame_replay.cpp
  ${_metal_dir}/port/rex/graphics/trace/replay_export.cpp
  ${_metal_dir}/port/rex/graphics/trace/texture_check.cpp
)

# rex_metal_precompile_m360_shaders (metal_headless_precompile.cc) reads the .m360 seed itself: a
# launcher calls it without loading the file system module. Hidden copies of the reader.
target_sources(rexgpu-xenos-metal PRIVATE
  ${REXGLUE_ROOT}/src/filesystem/m360_archive.cpp
  ${REXGLUE_ROOT}/src/filesystem/host_file_posix.cpp
)

foreach(_src
  port/rex/ui/metal/metal_presenter.mm
  port/rex/ui/metal/metal_immediate_drawer.mm
  port/rex/graphics/metal/metal_tile_resolve.cc
  port/rex/graphics/metal/metal_render_target_cache.cc
  port/rex/graphics/metal/metal_resolve_to_texture.cc
  port/rex/graphics/metal/metal_direct_host_resolve.cc
  port/rex/graphics/metal/metal_texture_cache.cc
  port/rex/graphics/metal/metal_command_processor.cc)
  set_property(SOURCE ${_metal_dir}/${_src} APPEND PROPERTY OBJECT_DEPENDS ${_metal_helpers_stamp})
endforeach()

# Compile settings of the Metal driver sources, shared with the offline shader translation tool.
set(_metal_include_dirs
  ${_metal_dir}/port
  ${_metal_dir}/port/include
  ${REXGLUE_ROOT}/thirdparty/dxbc
  ${REXGLUE_ROOT}/thirdparty/spdlog/include
  ${REXGLUE_ROOT}/thirdparty/sdl3/include
  ${REXGLUE_ROOT}/thirdparty/xxHash
  ${_metal_gen}
  ${_metal_gen}/include
  ${_metal_dir}
  ${REXGLUE_ROOT}/src
  ${REXGLUE_ROOT}
  ${REXGLUE_ROOT}/thirdparty/spdlog/include/spdlog/fmt/bundled
  ${_metal_deps}
  ${_msc}/include
  ${_msc}/include/metal_irconverter
  ${_msc}/include/metal_irconverter_runtime
)
set(_metal_definitions
  REX_GPU_XENOS_STATIC
  REX_GPU_TRACE=1
  REX_PLATFORM_MAC=1
  METAL_SHADER_CONVERTER_AVAILABLE=1
  IR_RUNTIME_METALCPP=1
  REX_METAL_NO_CONVERTER=1
  FMT_HEADER_ONLY=1
)
set(_metal_compile_options
  -include ${_metal_dir}/compat.h
  -fno-strict-aliasing
  -ffp-model=strict
  -fno-char8_t
  -fblocks
  -ferror-limit=0
  -Wno-unused-variable
  -Wno-error
)
target_include_directories(rexgpu-xenos-metal BEFORE PRIVATE ${_metal_include_dirs})
target_compile_definitions(rexgpu-xenos-metal PRIVATE ${_metal_definitions})
target_compile_options(rexgpu-xenos-metal PRIVATE ${_metal_compile_options})
target_link_libraries(rexgpu-xenos-metal PRIVATE
  rexgpu-xenos-base
  rexgpu
  rex::kernel
  xxHash::xxhash
  SDL3::SDL3
  z
  "-framework Metal"
  "-framework Foundation"
  "$<IF:$<BOOL:${IOS}>,-framework UIKit,-framework AppKit>"
  "-framework QuartzCore"
  "-framework MetalKit"
  "-framework ImageIO"
  "-framework CoreGraphics"
)
if(NOT CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
  target_link_libraries(rexgpu-xenos-metal PRIVATE
    "$<IF:$<BOOL:${IOS}>,-weak_framework MetalFX,-framework MetalFX>"
  )
endif()

if(REXGLUE_BUILD_TESTS)
  include(${_metal_dir}/tools/shader_golden/shader_golden.cmake)
endif()
