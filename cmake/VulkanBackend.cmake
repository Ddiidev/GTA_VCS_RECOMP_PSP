# Vulkan implementation of the VCS profile GPU interface.
find_package(Vulkan REQUIRED)
find_program(PSPRECOMP_GLSLANG glslangValidator REQUIRED)
set(PSPRECOMP_SHADER_DIR "${CMAKE_BINARY_DIR}/ge-shaders")
file(MAKE_DIRECTORY "${PSPRECOMP_SHADER_DIR}")
foreach(stage vert frag)
    add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_${stage}_spv.hpp"
        COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1
            "${VCS_PROFILE_DIR}/graphics/shaders/ge.${stage}"
            --vn "psp_ge_${stage}_spv"
            -o "${PSPRECOMP_SHADER_DIR}/ge_${stage}_spv.hpp"
        DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge.${stage}"
        VERBATIM)
endforeach()
add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_packed_vert_spv.hpp"
    COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1 -DPACKED_0115=1
        "${VCS_PROFILE_DIR}/graphics/shaders/ge.vert" --vn psp_ge_packed_vert_spv
        -o "${PSPRECOMP_SHADER_DIR}/ge_packed_vert_spv.hpp"
    DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge.vert"
    VERBATIM)
add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_model_vert_spv.hpp"
    COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1 -DRAW_MODEL=1
        "${VCS_PROFILE_DIR}/graphics/shaders/ge.vert" --vn psp_ge_model_vert_spv
        -o "${PSPRECOMP_SHADER_DIR}/ge_model_vert_spv.hpp"
    DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge.vert" "${VCS_PROFILE_DIR}/graphics/shaders/ge_model.glsl"
        "${VCS_PROFILE_DIR}/graphics/shaders/ge_model_decode.inc"
    VERBATIM)
set(VCS_FSR1_DIR "${VCS_PROFILE_DIR}/third_party/fsr1")
add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_post_spv.hpp"
    COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1 "-I${VCS_FSR1_DIR}"
        "${VCS_PROFILE_DIR}/graphics/shaders/ge_post.comp" --vn psp_ge_post_spv
        -o "${PSPRECOMP_SHADER_DIR}/ge_post_spv.hpp"
    DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge_post.comp"
        "${VCS_FSR1_DIR}/ffx_a.h" "${VCS_FSR1_DIR}/ffx_fsr1.h"
    VERBATIM)
add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_motion_spv.hpp"
    COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1
        "${VCS_PROFILE_DIR}/graphics/shaders/ge_motion.comp" --vn psp_ge_motion_spv
        -o "${PSPRECOMP_SHADER_DIR}/ge_motion_spv.hpp"
    DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge_motion.comp"
    VERBATIM)
foreach(pass flow interpolate)
    if(pass STREQUAL "flow")
        set(fg_defines -DESTIMATE_FLOW=1)
    else()
        set(fg_defines)
    endif()
    add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_fg_${pass}_spv.hpp"
        COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1 ${fg_defines}
            "${VCS_PROFILE_DIR}/graphics/shaders/ge_frame_generation.comp" --vn "psp_ge_fg_${pass}_spv"
            -o "${PSPRECOMP_SHADER_DIR}/ge_fg_${pass}_spv.hpp"
        DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge_frame_generation.comp"
        VERBATIM)
endforeach()
add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_clouds_vert_spv.hpp"
    COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1
        "${VCS_PROFILE_DIR}/graphics/shaders/ge_clouds.vert" --vn psp_ge_clouds_vert_spv
        -o "${PSPRECOMP_SHADER_DIR}/ge_clouds_vert_spv.hpp"
    DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge_clouds.vert"
    VERBATIM)
foreach(pass march resolve composite)
    string(TOUPPER "${pass}" pass_macro)
    add_custom_command(OUTPUT "${PSPRECOMP_SHADER_DIR}/ge_clouds_${pass}_spv.hpp"
        COMMAND "${PSPRECOMP_GLSLANG}" -V --target-env vulkan1.1 "-DCLOUD_${pass_macro}=1"
            "${VCS_PROFILE_DIR}/graphics/shaders/ge_clouds.frag" --vn "psp_ge_clouds_${pass}_spv"
            -o "${PSPRECOMP_SHADER_DIR}/ge_clouds_${pass}_spv.hpp"
        DEPENDS "${VCS_PROFILE_DIR}/graphics/shaders/ge_clouds.frag"
        VERBATIM)
endforeach()
add_library(vcs_vulkan STATIC
    "${VCS_PROFILE_DIR}/graphics/ge_gpu_backend_vulkan.cpp"
    "${PSPRECOMP_SHADER_DIR}/ge_vert_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_packed_vert_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_model_vert_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_frag_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_post_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_motion_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_fg_flow_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_fg_interpolate_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_clouds_vert_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_clouds_march_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_clouds_resolve_spv.hpp"
    "${PSPRECOMP_SHADER_DIR}/ge_clouds_composite_spv.hpp"
    "${VCS_PROFILE_DIR}/graphics/vulkan_dlss.cpp"
    "${VCS_PROFILE_DIR}/graphics/vulkan_fsr.cpp"
    "${VCS_PROFILE_DIR}/graphics/vcs_hdr_post.cpp")
target_include_directories(vcs_vulkan PUBLIC "${PROJECT_SOURCE_DIR}/runtime/include" "${VCS_PROFILE_DIR}/host" "${VCS_PROFILE_DIR}/graphics")
target_include_directories(vcs_vulkan PRIVATE "${PSPRECOMP_SHADER_DIR}" ${Vulkan_INCLUDE_DIRS})
set(VCS_DLSS_SDK_DIR "" CACHE PATH "Optional NVIDIA DLSS SDK v310.9.16 directory")
if(WIN32 AND VCS_DLSS_SDK_DIR AND EXISTS "${VCS_DLSS_SDK_DIR}/include/nvsdk_ngx_vk.h")
    target_compile_definitions(vcs_vulkan PRIVATE VCS_HAS_DLSS_SDK=1)
    find_program(VCS_PWSH NAMES pwsh powershell REQUIRED)
    set(VCS_DLSS_RUNTIME_DIR "${CMAKE_CURRENT_BINARY_DIR}/dlss")
    add_custom_command(OUTPUT "${VCS_DLSS_RUNTIME_DIR}/VcsDlssBridge.dll" "${VCS_DLSS_RUNTIME_DIR}/nvngx_dlss.dll"
        COMMAND "${VCS_PWSH}" -NoProfile -File "${VCS_PROFILE_DIR}/tools/build_dlss_bridge.ps1"
            -SdkDirectory "${VCS_DLSS_SDK_DIR}" -VulkanInclude "${Vulkan_INCLUDE_DIR}"
            -OutputDirectory "${VCS_DLSS_RUNTIME_DIR}"
        DEPENDS "${VCS_PROFILE_DIR}/graphics/vulkan_dlss.hpp" "${VCS_PROFILE_DIR}/graphics/vulkan_dlss_ngx.cpp"
            "${VCS_PROFILE_DIR}/tools/build_dlss_bridge.ps1"
            "${VCS_DLSS_SDK_DIR}/lib/Windows_x86_64/khr/x64/nvsdk_ngx_khr_s.lib"
            "${VCS_DLSS_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll"
        VERBATIM)
    add_custom_target(vcs_dlss_bridge DEPENDS "${VCS_DLSS_RUNTIME_DIR}/VcsDlssBridge.dll"
        "${VCS_DLSS_RUNTIME_DIR}/nvngx_dlss.dll")
else()
    target_compile_definitions(vcs_vulkan PRIVATE VCS_HAS_DLSS_SDK=0)
endif()
set(VCS_FSR_SDK_DIR "" CACHE PATH "Kits/FidelityFX directory from AMD FSR SDK 2.4")
set(VCS_FSR_RUNTIME
    "${VCS_FSR_SDK_DIR}/signedbin/amd_fidelityfx_loader_vk.dll"
    "${VCS_FSR_SDK_DIR}/signedbin/amd_fidelityfx_upscaler_vk.dll")
if(WIN32 AND EXISTS "${VCS_FSR_SDK_DIR}/upscalers/include/ffx_upscale.h")
    target_include_directories(vcs_vulkan PRIVATE "${VCS_FSR_SDK_DIR}")
    target_compile_definitions(vcs_vulkan PRIVATE VCS_HAS_FSR_SDK=1)
else()
    target_compile_definitions(vcs_vulkan PRIVATE VCS_HAS_FSR_SDK=0)
    unset(VCS_FSR_RUNTIME)
endif()
target_link_libraries(vcs_vulkan PRIVATE ${Vulkan_LIBRARY})
if(WIN32)
    target_link_libraries(vcs_vulkan PRIVATE dxgi dxguid)
endif()
target_compile_features(vcs_vulkan PUBLIC cxx_std_20)

function(vcs_stage_upscalers target)
    if(TARGET vcs_dlss_bridge)
        add_dependencies(${target} vcs_dlss_bridge)
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
            "${VCS_DLSS_RUNTIME_DIR}/VcsDlssBridge.dll" "${VCS_DLSS_RUNTIME_DIR}/nvngx_dlss.dll")
        add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${VCS_DLSS_RUNTIME_DIR}/VcsDlssBridge.dll" "${VCS_DLSS_RUNTIME_DIR}/nvngx_dlss.dll"
            "$<TARGET_FILE_DIR:${target}>" VERBATIM)
    endif()
    if(VCS_FSR_RUNTIME)
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${VCS_FSR_RUNTIME}")
        add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            ${VCS_FSR_RUNTIME} "$<TARGET_FILE_DIR:${target}>" VERBATIM)
        if(EXISTS "${VCS_FSR_SDK_DIR}/../../docs/license.md")
            add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${VCS_FSR_SDK_DIR}/../../docs/license.md" "$<TARGET_FILE_DIR:${target}>/AMD-FSR-LICENSE.md" VERBATIM)
        endif()
    endif()
endfunction()

if(PSPRECOMP_BUILD_PROFILE_TESTS)
    add_executable(vcs_vulkan_tests "${VCS_PROFILE_DIR}/tests/vulkan_backend_tests.cpp"
        "${VCS_PROFILE_DIR}/graphics/texture_replacements.cpp"
        "${VCS_PROFILE_DIR}/graphics/graphics_settings.cpp"
        "${VCS_PROFILE_DIR}/graphics/vcs_draw_distance_patch.cpp"
        "${VCS_PROFILE_DIR}/host/vcs_config.cpp"
        "${VCS_PROFILE_DIR}/host/vcs_camera_input.cpp"
        "${VCS_PROFILE_DIR}/host/vcs_vehicle_input.cpp")
    target_link_libraries(vcs_vulkan_tests PRIVATE vcs_vulkan psprecomp_core)
    if(WIN32)
        target_link_libraries(vcs_vulkan_tests PRIVATE windowscodecs)
    else()
        target_link_libraries(vcs_vulkan_tests PRIVATE ${PNG_LIBRARIES})
    endif()
    vcs_stage_upscalers(vcs_vulkan_tests)
    add_test(NAME vcs_vulkan_tests COMMAND vcs_vulkan_tests)
endif()
