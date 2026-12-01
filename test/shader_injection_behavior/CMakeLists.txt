add_renodx_runtime_addon(shader_injection_behavior_addon addon.cpp)

add_renodx_runtime_executable(
  shader_injection_behavior_dx12_app
  dx12_app.cpp
  d3d12
  dxgi
)
add_renodx_runtime_executable(shader_injection_behavior_tests tests.cpp)
add_dependencies(shader_injection_behavior_tests
  shader_injection_behavior_addon
  shader_injection_behavior_dx12_app
  renodx_test_reshade_runtime
)
add_dependencies(renodx_test_suites shader_injection_behavior_tests)

add_test(
  NAME shader_injection_behavior_d3d12
  COMMAND shader_injection_behavior_tests
    root-signature
    $<TARGET_FILE:shader_injection_behavior_dx12_app>
    $<TARGET_FILE:shader_injection_behavior_addon>
    ${RENODX_TEST_RESHADE_DIR}
)
set_tests_properties(shader_injection_behavior_d3d12 PROPERTIES
  LABELS "shader_injection;root_signature;runtime;d3d12"
  TIMEOUT 60
)

add_test(
  NAME descriptor_range_ownership_d3d12
  COMMAND shader_injection_behavior_tests
    descriptor-ownership
    $<TARGET_FILE:shader_injection_behavior_dx12_app>
    $<TARGET_FILE:shader_injection_behavior_addon>
    ${RENODX_TEST_RESHADE_DIR}
)
set_tests_properties(descriptor_range_ownership_d3d12 PROPERTIES
  LABELS "shader_injection;descriptor;ownership;runtime;d3d12"
  TIMEOUT 60
)

add_test(
  NAME shader_device_reload_d3d12
  COMMAND shader_injection_behavior_tests
    device-reload
    $<TARGET_FILE:shader_injection_behavior_dx12_app>
    $<TARGET_FILE:shader_injection_behavior_addon>
    ${RENODX_TEST_RESHADE_DIR}
)
set_tests_properties(shader_device_reload_d3d12 PROPERTIES
  LABELS "shader_injection;lifecycle;runtime;d3d12"
  TIMEOUT 60
)

add_renodx_runtime_addon(selective_injection_addon selective_addon.cpp d3dcompiler)
add_renodx_runtime_addon(baked_injection_addon baked_addon.cpp)
add_renodx_runtime_executable(baked_injection_dx12_app baked_dx12_app.cpp d3d12 dxgi d3dcompiler)
add_dependencies(shader_injection_behavior_tests baked_injection_addon baked_injection_dx12_app)
add_test(
  NAME baked_injection_cache_d3d12
  COMMAND shader_injection_behavior_tests baked
    $<TARGET_FILE:baked_injection_dx12_app>
    $<TARGET_FILE:baked_injection_addon>
    ${RENODX_TEST_RESHADE_DIR}
)
set_tests_properties(baked_injection_cache_d3d12 PROPERTIES
  LABELS "shader_injection;baked;cache;runtime;d3d12"
  TIMEOUT 60
)
add_renodx_runtime_executable(selective_injection_dx12_app selective_dx12_app.cpp d3d12 dxgi d3dcompiler)
add_dependencies(shader_injection_behavior_tests selective_injection_addon selective_injection_dx12_app devkit)

add_test(
  NAME selective_injection_d3d12
  COMMAND shader_injection_behavior_tests selective
    $<TARGET_FILE:selective_injection_dx12_app>
    $<TARGET_FILE:selective_injection_addon>
    ${RENODX_TEST_RESHADE_DIR}
)
set_tests_properties(selective_injection_d3d12 PROPERTIES
  LABELS "shader_injection;selective;runtime;d3d12"
  TIMEOUT 60
)

add_test(
  NAME selective_injection_coload_d3d12
  COMMAND shader_injection_behavior_tests selective-coload
    $<TARGET_FILE:selective_injection_dx12_app>
    $<TARGET_FILE:selective_injection_addon>
    ${RENODX_TEST_RESHADE_DIR}
    $<TARGET_FILE:devkit>
)
set_tests_properties(selective_injection_coload_d3d12 PROPERTIES
  LABELS "shader_injection;selective;coload;runtime;d3d12"
  TIMEOUT 60
)

add_test(
  NAME selective_injection_coload_last_d3d12
  COMMAND shader_injection_behavior_tests selective-coload-last
    $<TARGET_FILE:selective_injection_dx12_app>
    $<TARGET_FILE:selective_injection_addon>
    ${RENODX_TEST_RESHADE_DIR}
    $<TARGET_FILE:devkit>
)
set_tests_properties(selective_injection_coload_last_d3d12 PROPERTIES
  LABELS "shader_injection;selective;coload;runtime;d3d12"
  TIMEOUT 60
)