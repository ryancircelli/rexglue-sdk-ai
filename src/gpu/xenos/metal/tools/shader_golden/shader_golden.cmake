# SPDX-License-Identifier: 0BSD
# Offline Metal shader translation golden test.
#
# msl_xlate_tool runs the Metal driver's own Xenos -> DXBC -> MSL translators on the synthetic
# microcode fixtures in fixtures/ (written by gen_fixtures.py) and run_golden.py compares the
# SHA-256 of every output (DXBC container, MSL source, binding sidecar, disassembly, exit status)
# with golden.txt. Any change to the translators or the types they consume must keep it
# byte-identical, or regenerate golden.txt deliberately with --update.

# The tool links the driver's own object files, so it runs exactly the translators the driver ships.
add_executable(msl_xlate_tool
  ${_metal_dir}/port/rex/graphics/metal/tools/msl_xlate_tool.cc
  $<FILTER:$<TARGET_OBJECTS:rexgpu-xenos-metal>,EXCLUDE,rexglue_host_alloc_stub>
)
rexglue_link_host_allocator(msl_xlate_tool)
target_include_directories(msl_xlate_tool PRIVATE ${REXGPU_XENOS_INCLUDE_DIRS})
target_include_directories(msl_xlate_tool BEFORE PRIVATE ${_metal_include_dirs})
target_compile_definitions(msl_xlate_tool PRIVATE ${_metal_definitions})
target_compile_options(msl_xlate_tool PRIVATE ${_metal_compile_options})
get_target_property(_metal_link_libraries rexgpu-xenos-metal LINK_LIBRARIES)
target_link_libraries(msl_xlate_tool PRIVATE ${_metal_link_libraries})
add_dependencies(msl_xlate_tool rexgpu-xenos-metal)

# The CTest test metal_shader_translation_golden is registered in tests/unit/CMakeLists.txt.
