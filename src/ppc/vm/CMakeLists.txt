add_library(rexppc-vm STATIC vm.cpp entry_slots.cpp native_hooks.cpp)
add_library(rex::ppc-vm ALIAS rexppc-vm)
target_include_directories(rexppc-vm PRIVATE ${PROJECT_SOURCE_DIR}/thirdparty)
target_link_libraries(rexppc-vm PUBLIC rexppc)

# Binds a loaded title to the VM: imports, kernel entries and the guest entry pool.
add_library(rexppc-vm-runtime STATIC vm_runtime_bridge.cpp)
target_link_libraries(rexppc-vm-runtime PUBLIC rexppc-vm rexkernel)

# librexppc-vm: the VM title app behind rex_ios_run_title_vm, which hosts load to run any title
# without a game library. Same file name as the static core, different extension.
add_library(rexppc-vm-title SHARED vm_title.cpp)
add_library(rex::ppc-vm-title ALIAS rexppc-vm-title)
set_target_properties(
  rexppc-vm-title PROPERTIES OUTPUT_NAME rexppc-vm CXX_VISIBILITY_PRESET hidden
                             VISIBILITY_INLINES_HIDDEN ON
)
target_link_libraries(rexppc-vm-title PUBLIC rexbase PRIVATE rexppc-vm-runtime rexapp)
rexglue_link_host_allocator(rexppc-vm-title)

function (_rexppc_vm_runner_modules)
  foreach (module IN ITEMS rexgpu-xenos-null rexgpu-xenos-metal rexapu-sdl3 rexhid-sdl3
                           rexhid-script rexui-sdl3)
    if (TARGET ${module})
      add_dependencies(ppc-vm-runner ${module})
    endif ()
  endforeach ()
endfunction ()

if (NOT IOS)
  add_executable(ppc-vm-runner runner/vm_runner.cpp)
  target_link_libraries(ppc-vm-runner PRIVATE rexppc-vm-title)
  rexglue_link_host_allocator(ppc-vm-runner)
  # Provider modules load at runtime from the output folder; --vm-live uses the real drivers.
  add_dependencies(ppc-vm-runner rexfilesystem rexapu rexhid rexui rexgpu rexxam rexxbdm)
  # Deferred: those targets are defined in directories configured after this one.
  cmake_language(
    DEFER DIRECTORY ${PROJECT_SOURCE_DIR} CALL _rexppc_vm_runner_modules
  )
endif ()
