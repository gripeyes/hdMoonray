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

configure_file(HdMoonrayRendererPlugin_Viewport.ds.in HdMoonrayRendererPlugin_Viewport.ds @ONLY)
install(FILES
        HdMoonrayRendererDebugPlugin_Viewport.ds
        ${CMAKE_CURRENT_BINARY_DIR}/HdMoonrayRendererPlugin_Viewport.ds
        DESTINATION plugin/houdini/soho/parameters
)
