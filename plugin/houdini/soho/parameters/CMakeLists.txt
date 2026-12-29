# Copyright 2023-2024 DreamWorks Animation LLC
# SPDX-License-Identifier: Apache-2.0

if(APPLE)
    set(oidn_label "Enable Denoising (Legacy OIDN)")
    set(oidn_disable "")
    set(oidn_help "Legacy switch. Denoising runs when either denoising switch is on. macOS always uses OIDN.")
    set(denoise_guiding_disable "{ enableDenoise == 0 enableOIDN == 0 }")
else()
    set(oidn_label "Use OIDN Denoising")
    set(oidn_disable [[        disablewhen "{ enableDenoise == 0 }"]])
    set(oidn_help "Use Open Image Denoise (OIDN) instead of OptiX.")
    set(denoise_guiding_disable "{ enableDenoise == 0 } { enableOIDN == 0 }")
endif()

# Both renderers have the same panel, apart from what only the Arras renderer can do
set(panel_name "Moonray")
set(panel_label "Moonray")
configure_file(HdMoonrayRendererPlugin_Viewport.ds.in HdMoonrayRendererPlugin_Viewport.ds @ONLY)

set(panel_name "Moonray (debug)")
set(panel_label "Moonray (Direct)")
configure_file(HdMoonrayRendererPlugin_Viewport.ds.in HdMoonrayRendererDebugPlugin_Viewport.ds.all @ONLY)
file(READ ${CMAKE_CURRENT_BINARY_DIR}/HdMoonrayRendererDebugPlugin_Viewport.ds.all panel)
while(panel MATCHES "//arras{")
    string(FIND "${panel}" "//arras{" begin)
    string(FIND "${panel}" "//arras}" end)
    math(EXPR end "${end} + 9")
    string(SUBSTRING "${panel}" 0 ${begin} before)
    string(SUBSTRING "${panel}" ${end} -1 after)
    set(panel "${before}${after}")
endwhile()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/HdMoonrayRendererDebugPlugin_Viewport.ds "${panel}")

install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/HdMoonrayRendererDebugPlugin_Viewport.ds
        ${CMAKE_CURRENT_BINARY_DIR}/HdMoonrayRendererPlugin_Viewport.ds
        DESTINATION plugin/houdini/soho/parameters
)
