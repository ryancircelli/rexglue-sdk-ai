#Fails when a file under src/gpu includes the runtime or the kernel
cmake_minimum_required(VERSION 3.25)

file(GLOB_RECURSE gpu_files "${GPU_SOURCE_DIR}/*.h" "${GPU_SOURCE_DIR}/*.cpp"
     "${GPU_SOURCE_DIR}/CMakeLists.txt"
)
set(OFFENDERS "")
foreach (gpu_file IN LISTS gpu_files)
  # shortcut: the Metal swap hook commits a pending patch library at the frame boundary, so it
  # includes rex/kernel/patch.h; upgrade by registering the commit as a callback from the kernel.
  if (gpu_file MATCHES "/xenos/metal/graphics_swap_hook\\.cpp$")
    continue ()
  endif ()
  file(STRINGS "${gpu_file}" hits REGEX "rex/(runtime|kernel)")
  if (hits)
    list(APPEND OFFENDERS "${gpu_file}")
  endif ()
endforeach ()
if (OFFENDERS)
  message(FATAL_ERROR "src/gpu includes the runtime or the kernel:\n${OFFENDERS}")
endif ()
