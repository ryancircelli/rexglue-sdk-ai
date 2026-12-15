# SPDX-License-Identifier: BSD-3-Clause
# Differential fuzzer: recompiled (AOT) code against the zero-JIT VM, see ppc_diff_fuzz.cpp.

# Seeded state, the two runners and the comparison, shared with the Catch2 corpus test.
add_library(ppc_diff_fuzz_runtime STATIC diff_fuzz_runtime.cpp)
target_include_directories(ppc_diff_fuzz_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(ppc_diff_fuzz_runtime PRIVATE ${PROJECT_SOURCE_DIR}/thirdparty)
target_link_libraries(ppc_diff_fuzz_runtime PUBLIC rexppc-vm)

add_executable(ppc_diff_fuzz ppc_diff_fuzz.cpp)
target_include_directories(
  ppc_diff_fuzz PRIVATE ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/thirdparty/disasm
)
target_link_libraries(ppc_diff_fuzz PRIVATE ppc_diff_fuzz_runtime rexcodegen disasm tomlplusplus)
rexglue_link_host_allocator(ppc_diff_fuzz)

# The include folders and definitions recompiled code needs, one per line, for the clang++ the
# fuzzer runs on each generated batch.
set(_ppc_diff_fuzz_flags ${CMAKE_CURRENT_BINARY_DIR}/ppc_diff_fuzz_flags_$<CONFIG>.txt)
set(_ppc_diff_fuzz_includes "$<TARGET_PROPERTY:ppc_diff_fuzz_runtime,INCLUDE_DIRECTORIES>")
set(_ppc_diff_fuzz_defines "$<TARGET_PROPERTY:ppc_diff_fuzz_runtime,COMPILE_DEFINITIONS>")
file(
  GENERATE
  OUTPUT ${_ppc_diff_fuzz_flags}
  CONTENT "-I$<JOIN:${_ppc_diff_fuzz_includes},\n-I>\n-D$<JOIN:${_ppc_diff_fuzz_defines},\n-D>\n"
)
target_compile_definitions(
  ppc_diff_fuzz PRIVATE PPC_DIFF_FUZZ_FLAGS_FILE="${_ppc_diff_fuzz_flags}"
                        PPC_DIFF_FUZZ_LIB_DIR="$<TARGET_FILE_DIR:rexppc>"
)
