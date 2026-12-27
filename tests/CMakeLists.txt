add_executable(hdmoonray_layer_edits_test TestLayerEdits.cc)
target_link_libraries(hdmoonray_layer_edits_test PRIVATE hydramoonray)
HdMoonray_cxx_compile_features(hdmoonray_layer_edits_test)
HdMoonray_cxx_compile_definitions(hdmoonray_layer_edits_test)
add_test(NAME hdmoonray_layer_edits COMMAND hdmoonray_layer_edits_test)
set_tests_properties(hdmoonray_layer_edits PROPERTIES
    LABELS "unit"
    ENVIRONMENT "RDL2_DSO_PATH=${CMAKE_INSTALL_PREFIX}/rdl2dso.proxy:${CMAKE_INSTALL_PREFIX}/rdl2dso")

add_executable(hdmoonray_primvar_sampling_test TestPrimvarSampling.cc)
target_link_libraries(hdmoonray_primvar_sampling_test PRIVATE hydramoonray)
HdMoonray_cxx_compile_features(hdmoonray_primvar_sampling_test)
HdMoonray_cxx_compile_definitions(hdmoonray_primvar_sampling_test)
add_test(NAME hdmoonray_primvar_sampling COMMAND hdmoonray_primvar_sampling_test)
set_tests_properties(hdmoonray_primvar_sampling PROPERTIES
    LABELS "unit"
    ENVIRONMENT "RDL2_DSO_PATH=${CMAKE_INSTALL_PREFIX}/rdl2dso.proxy:${CMAKE_INSTALL_PREFIX}/rdl2dso")

add_executable(hdmoonray_renderpass_convergence_test TestRenderPassConvergence.cc)
target_link_libraries(hdmoonray_renderpass_convergence_test PRIVATE hydramoonray)
HdMoonray_cxx_compile_features(hdmoonray_renderpass_convergence_test)
HdMoonray_cxx_compile_definitions(hdmoonray_renderpass_convergence_test)
add_test(NAME hdmoonray_renderpass_convergence COMMAND hdmoonray_renderpass_convergence_test)
set_tests_properties(hdmoonray_renderpass_convergence PROPERTIES
    LABELS "unit"
    ENVIRONMENT "RDL2_DSO_PATH=${CMAKE_INSTALL_PREFIX}/rdl2dso.proxy:${CMAKE_INSTALL_PREFIX}/rdl2dso")

add_executable(hdmoonray_compatibility_test TestCompatibility.cc)
target_link_libraries(hdmoonray_compatibility_test PRIVATE hydramoonray)
HdMoonray_cxx_compile_features(hdmoonray_compatibility_test)
HdMoonray_cxx_compile_definitions(hdmoonray_compatibility_test)
add_test(NAME hdmoonray_compatibility COMMAND hdmoonray_compatibility_test)
set_tests_properties(hdmoonray_compatibility PROPERTIES
    LABELS "unit"
    ENVIRONMENT "RDL2_DSO_PATH=${CMAKE_INSTALL_PREFIX}/rdl2dso.proxy:${CMAKE_INSTALL_PREFIX}/rdl2dso")

add_executable(hdmoonray_fixture_lights_test TestFixtureLights.cc)
target_link_libraries(hdmoonray_fixture_lights_test PRIVATE hydramoonray)
HdMoonray_cxx_compile_features(hdmoonray_fixture_lights_test)
HdMoonray_cxx_compile_definitions(hdmoonray_fixture_lights_test)
add_test(NAME hdmoonray_fixture_lights COMMAND hdmoonray_fixture_lights_test)
set_tests_properties(hdmoonray_fixture_lights PROPERTIES
    LABELS "unit"
    ENVIRONMENT "RDL2_DSO_PATH=${CMAKE_INSTALL_PREFIX}/rdl2dso.proxy:${CMAKE_INSTALL_PREFIX}/rdl2dso")
