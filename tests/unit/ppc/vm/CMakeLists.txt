add_executable(ppc_vm_tests vm_test.cpp vm_boot_test.cpp vm_bench_test.cpp vm_stop_test.cpp
                            native_hooks_test.cpp)
target_include_directories(ppc_vm_tests PRIVATE ${PROJECT_SOURCE_DIR}/thirdparty
                                                ${PROJECT_SOURCE_DIR}/src/ppc/vm)
target_link_libraries(ppc_vm_tests PRIVATE rexppc-vm Catch2::Catch2WithMain)
catch_discover_tests(ppc_vm_tests TEST_SPEC "~[bench]")
rexglue_link_host_allocator(ppc_vm_tests)
