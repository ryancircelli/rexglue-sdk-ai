add_library(rexhid-script SHARED script_input_driver.cpp)
add_library(rex::hid-script ALIAS rexhid-script)
rexglue_link_host_allocator(rexhid-script)
set_target_properties(
  rexhid-script
  PROPERTIES EXPORT_NAME hid-script
             CXX_VISIBILITY_PRESET hidden
             VISIBILITY_INLINES_HIDDEN ON
)
rexglue_add_version_resource(rexhid-script DESCRIPTION "ReXGlue scripted gamepads")
target_include_directories(rexhid-script PRIVATE ${REXGLUE_ROOT}/src)
target_link_libraries(rexhid-script PRIVATE rexbase )
