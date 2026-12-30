set(VCS_DLSS_SDK_DIR "" CACHE PATH "Optional NVIDIA DLSS SDK v310.9.16 directory")
set(VCS_FSR_SDK_DIR "" CACHE PATH "Optional Kits/FidelityFX directory from AMD FSR SDK 2.4")
set(VCS_XESS_SDK_DIR "" CACHE PATH "Optional Intel XeSS SDK directory")

function(vcs_stage_dx12_upscalers target)
    set(runtime_files)
    if(VCS_DLSS_SDK_DIR)
        find_program(VCS_PWSH NAMES pwsh powershell REQUIRED)
        set(ngx_lib "${VCS_DLSS_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
        set(ngx_dll "${VCS_DLSS_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll")
        set(ngx_fg_dll "${VCS_DLSS_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlssg.dll")
        set(bridge_dir "${CMAKE_CURRENT_BINARY_DIR}/dlss")
        set(bridge_dll "${bridge_dir}/VcsDx12DlssBridge.dll")
        set(staged_ngx "${bridge_dir}/nvngx_dlss.dll")
        set(dlss_outputs "${bridge_dll}" "${staged_ngx}")
        set(dlss_depends "${VCS_PROFILE_DIR}/graphics/dx12_dlss_bridge.hpp"
            "${VCS_PROFILE_DIR}/graphics/dx12_dlss_ngx.cpp"
            "${VCS_PROFILE_DIR}/tools/build_dlss_bridge.ps1"
            "${ngx_lib}" "${ngx_dll}")
        if(EXISTS "${ngx_fg_dll}")
            list(APPEND dlss_outputs "${bridge_dir}/nvngx_dlssg.dll")
            list(APPEND dlss_depends "${ngx_fg_dll}")
        endif()
        add_custom_command(OUTPUT ${dlss_outputs}
            COMMAND "${VCS_PWSH}" -NoProfile -File "${VCS_PROFILE_DIR}/tools/build_dlss_bridge.ps1"
                -Backend DirectX12 -SdkDirectory "${VCS_DLSS_SDK_DIR}" -OutputDirectory "${bridge_dir}"
            DEPENDS ${dlss_depends}
            VERBATIM)
        add_custom_target(vcs_dx12_dlss DEPENDS ${dlss_outputs})
        add_dependencies(${target} vcs_dx12_dlss)
        list(APPEND runtime_files ${dlss_outputs})
        if(EXISTS "${VCS_DLSS_SDK_DIR}/LICENSE.txt")
            add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${VCS_DLSS_SDK_DIR}/LICENSE.txt" "$<TARGET_FILE_DIR:${target}>/NVIDIA-DLSS-LICENSE.txt" VERBATIM)
        endif()
    endif()

    if(VCS_XESS_SDK_DIR)
        add_library(vcs_dx12_xefg SHARED "${VCS_PROFILE_DIR}/graphics/dx12_xess_fg_bridge.cpp")
        target_include_directories(vcs_dx12_xefg PRIVATE "${VCS_XESS_SDK_DIR}/inc")
        target_link_libraries(vcs_dx12_xefg PRIVATE
            "${VCS_XESS_SDK_DIR}/lib/libxess_fg.lib" "${VCS_XESS_SDK_DIR}/lib/libxell.lib")
        if(MINGW)
            target_link_options(vcs_dx12_xefg PRIVATE -static-libgcc -static-libstdc++)
        endif()
        set_target_properties(vcs_dx12_xefg PROPERTIES PREFIX "" OUTPUT_NAME VcsDx12XeFgBridge)
        add_dependencies(${target} vcs_dx12_xefg)
        list(APPEND runtime_files "$<TARGET_FILE:vcs_dx12_xefg>"
            "${VCS_XESS_SDK_DIR}/bin/libxess_fg.dll" "${VCS_XESS_SDK_DIR}/bin/libxell.dll")
        if(EXISTS "${VCS_XESS_SDK_DIR}/LICENSE.txt")
            add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${VCS_XESS_SDK_DIR}/LICENSE.txt" "$<TARGET_FILE_DIR:${target}>/INTEL-XESS-LICENSE.txt" VERBATIM)
        endif()
    endif()

    if(VCS_FSR_SDK_DIR)
        if(NOT EXISTS "${VCS_FSR_SDK_DIR}/api/include/dx12/ffx_api_dx12.h")
            message(FATAL_ERROR "VCS_FSR_SDK_DIR must contain the DirectX 12 headers from AMD FSR SDK 2.4")
        endif()
        set_property(SOURCE graphics/dx12_fsr.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${VCS_FSR_SDK_DIR}")
        set_property(SOURCE graphics/dx12_fsr.cpp APPEND PROPERTY COMPILE_DEFINITIONS VCS_HAS_DX12_FSR_SDK=1)
        list(APPEND runtime_files "${VCS_FSR_SDK_DIR}/signedbin/amd_fidelityfx_loader_dx12.dll"
                                  "${VCS_FSR_SDK_DIR}/signedbin/amd_fidelityfx_upscaler_dx12.dll")
        add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${VCS_FSR_SDK_DIR}/docs/license.md" "$<TARGET_FILE_DIR:${target}>/AMD-FSR-LICENSE.md" VERBATIM)
    endif()

    if(runtime_files)
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${runtime_files})
        add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            ${runtime_files} "$<TARGET_FILE_DIR:${target}>" VERBATIM)
    endif()
endfunction()
