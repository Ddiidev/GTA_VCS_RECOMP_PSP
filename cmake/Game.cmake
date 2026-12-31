set(VCS_PROFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
if(NOT EXISTS "${VCS_PROFILE_DIR}/game/generated/generated_registry.cpp")
    message(FATAL_ERROR
        "Local game code is missing. Run tools/import_game.py with a supported "
        "ULUS10160 1.03 ISO before building VCSNative.")
endif()
if(APPLE)
    link_libraries("-framework CoreGraphics")
endif()

if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang"
        AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 17
        AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18
        AND (CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" OR "arm64" IN_LIST CMAKE_OSX_ARCHITECTURES))
    message(FATAL_ERROR
        "Apple Clang 17 miscompiles VCS AOT unit 0143 on ARM64 (machine instruction "
        "verifier: virtual register definition does not dominate its uses). "
        "Use LLVM Clang 21 with the macOS SDK; tools/build.sh configures it. "
        "Do not disable AOT optimization to hide this failure.")
endif()

set(VCS_GENERATED_DEBUG_OPTION "-g0")
if(PSPRECOMP_ENABLE_SANITIZERS)
    set(VCS_GENERATED_DEBUG_OPTION "-g")
endif()

# Keep the enormous generated AOT corpus out of MSVC whole-program/LTCG IR by
# default.  Stage 45.8/45.9 cross-unit state makes whole-program analysis of all
# 234 generated units extremely memory hungry on Windows.  The AOT units are
# still fully optimized per translation unit; host/runtime code may still use
# PSPRECOMP_LTO.
option(PSPRECOMP_VCS_AOT_LTO
    "Include generated VCS AOT units in MSVC whole-program optimization" OFF)

option(PSPRECOMP_PROFILE_GUIDED_AOT
    "Optimize the measured VCS hot AOT units above the base generated level" ON)
set(VCS_HOT_OPT_DEFAULT "1")
set(VCS_DX12_CITY_AOT OFF)
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
        AND CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT PSPRECOMP_ENABLE_SANITIZERS)
    set(VCS_DX12_CITY_AOT ON)
    set(VCS_HOT_OPT_DEFAULT "3")
endif()
set(PSPRECOMP_HOT_GENERATED_OPT_LEVEL "${VCS_HOT_OPT_DEFAULT}" CACHE STRING
    "Optimization level for profile-guided VCS AOT units (0, 1, 2 or 3)")
set_property(CACHE PSPRECOMP_HOT_GENERATED_OPT_LEVEL PROPERTY STRINGS 0 1 2 3)
if(NOT PSPRECOMP_HOT_GENERATED_OPT_LEVEL MATCHES "^[0-3]$")
    message(FATAL_ERROR "PSPRECOMP_HOT_GENERATED_OPT_LEVEL must be 0, 1, 2 or 3")
endif()

# Full /Ob3 is valuable at runtime but several large, cold units still make
# MSVC spend minutes and close to a gigabyte per compiler process. Keep those
# units buildable, then override this level only for the measured hot corpus.
set(PSPRECOMP_GENERATED_INLINE_LEVEL "0" CACHE STRING
    "MSVC /Ob level for generated VCS AOT units (0, 1, 2 or 3)")
set_property(CACHE PSPRECOMP_GENERATED_INLINE_LEVEL PROPERTY STRINGS 0 1 2 3)
if(NOT PSPRECOMP_GENERATED_INLINE_LEVEL MATCHES "^[0-3]$")
    message(FATAL_ERROR "PSPRECOMP_GENERATED_INLINE_LEVEL must be 0, 1, 2 or 3")
endif()
set(PSPRECOMP_HOT_GENERATED_INLINE_LEVEL "3" CACHE STRING
    "MSVC /Ob level for measured hot VCS AOT units (0, 1, 2 or 3)")
set_property(CACHE PSPRECOMP_HOT_GENERATED_INLINE_LEVEL PROPERTY STRINGS 0 1 2 3)
if(NOT PSPRECOMP_HOT_GENERATED_INLINE_LEVEL MATCHES "^[0-3]$")
    message(FATAL_ERROR "PSPRECOMP_HOT_GENERATED_INLINE_LEVEL must be 0, 1, 2 or 3")
endif()

file(GLOB VCS_GENERATED CONFIGURE_DEPENDS "${VCS_PROFILE_DIR}/game/generated/*.cpp")
if(MSVC)
    if(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "0")
        set(VCS_GENERATED_MSVC_OPT "/Od")
    elseif(PSPRECOMP_GENERATED_OPT_LEVEL STREQUAL "3")
        set(VCS_GENERATED_MSVC_OPT "/Ox")
    else()
        set(VCS_GENERATED_MSVC_OPT "/O${PSPRECOMP_GENERATED_OPT_LEVEL}")
    endif()
    set(VCS_GENERATED_MSVC_OPTIONS
        "${VCS_GENERATED_MSVC_OPT};/Ob${PSPRECOMP_GENERATED_INLINE_LEVEL};/bigobj;${PSPRECOMP_MSVC_MP_FLAG}")
    if(PSPRECOMP_LTO AND NOT PSPRECOMP_VCS_AOT_LTO)
        # CMAKE_INTERPROCEDURAL_OPTIMIZATION adds /GL at target scope.  /GL- on
        # these sources overrides it so the linker receives native .obj code
        # instead of 234 giant LTCG IR modules.
        string(APPEND VCS_GENERATED_MSVC_OPTIONS ";/GL-")
    endif()
    set_source_files_properties(${VCS_GENERATED} PROPERTIES COMPILE_OPTIONS
        "${VCS_GENERATED_MSVC_OPTIONS}")
else()
    set_source_files_properties(${VCS_GENERATED} PROPERTIES COMPILE_OPTIONS
        "-O${PSPRECOMP_GENERATED_OPT_LEVEL};${VCS_GENERATED_DEBUG_OPTION}")
endif()

if(PSPRECOMP_PROFILE_GUIDED_AOT)
    # This unit is hot in the current capture and finishes /Ob3 without
    # triggering MSVC's pathological optimizer growth. It also contains the
    # validated native collision leaf at guest PC 0x088B1554. Other measured
    # units remain /Ob0 until their oversized helpers are split/noinline.
    set(VCS_HOT_UNIT_IDS
        0043)
    if(VCS_DX12_CITY_AOT)
        # Most frequent generated units sampled on the DX12 city route.
        # Keep MSVC's inlining workaround and other platforms independent.
        list(APPEND VCS_HOT_UNIT_IDS
            0011 0018 0022 0023 0024 0036 0044 0067 0084 0085
            0086 0089 0091 0129 0142 0152 0154 0163 0173)
    endif()
    set(VCS_HOT_SOURCES)
    foreach(VCS_UNIT_ID IN LISTS VCS_HOT_UNIT_IDS)
        set(VCS_UNIT_SOURCE "${VCS_PROFILE_DIR}/game/generated/generated_unit_${VCS_UNIT_ID}.cpp")
        if(NOT EXISTS "${VCS_UNIT_SOURCE}")
            message(FATAL_ERROR "VCS profile-guided AOT unit is missing: ${VCS_UNIT_SOURCE}")
        endif()
        list(APPEND VCS_HOT_SOURCES "${VCS_UNIT_SOURCE}")
    endforeach()
    if(MSVC)
        if(PSPRECOMP_HOT_GENERATED_OPT_LEVEL STREQUAL "0")
            set(VCS_HOT_MSVC_OPT "/Od")
        elseif(PSPRECOMP_HOT_GENERATED_OPT_LEVEL STREQUAL "3")
            set(VCS_HOT_MSVC_OPT "/Ox")
        else()
            set(VCS_HOT_MSVC_OPT "/O${PSPRECOMP_HOT_GENERATED_OPT_LEVEL}")
        endif()
        set(VCS_HOT_MSVC_OPTIONS
            "${VCS_HOT_MSVC_OPT};/Ob${PSPRECOMP_HOT_GENERATED_INLINE_LEVEL};/bigobj;${PSPRECOMP_MSVC_MP_FLAG}")
        if(PSPRECOMP_LTO AND NOT PSPRECOMP_VCS_AOT_LTO)
            string(APPEND VCS_HOT_MSVC_OPTIONS ";/GL-")
        endif()
        set_source_files_properties(${VCS_HOT_SOURCES} PROPERTIES COMPILE_OPTIONS
            "${VCS_HOT_MSVC_OPTIONS}")
    else()
        set_source_files_properties(${VCS_HOT_SOURCES} PROPERTIES COMPILE_OPTIONS
            "-O${PSPRECOMP_HOT_GENERATED_OPT_LEVEL};${VCS_GENERATED_DEBUG_OPTION}")
    endif()
endif()

if(MSVC AND PSPRECOMP_NATIVE_AVX2)
    # MSVC 19.44's AVX2 optimizer crashes (C1001/c2.dll) on this translation
    # unit, while the identical /Ox /Ob0 compile completes in ~3 s with AVX.
    # Keep AVX2 for the host and the other AOT units; append the weaker ISA only
    # to the known compiler-bug trigger (the last /arch switch wins in cl.exe).
    set(PSPRECOMP_VCS_MSVC_AVX_FALLBACK_UNITS "0018;0022;0035;0089;0091;0117;0164" CACHE STRING
        "Generated VCS units forced to AVX because MSVC 19.44 crashes with AVX2")
    set(VCS_MSVC_AVX_FALLBACK_SOURCES)
    foreach(VCS_UNIT_ID IN LISTS PSPRECOMP_VCS_MSVC_AVX_FALLBACK_UNITS)
        set(VCS_UNIT_SOURCE "${VCS_PROFILE_DIR}/game/generated/generated_unit_${VCS_UNIT_ID}.cpp")
        if(NOT EXISTS "${VCS_UNIT_SOURCE}")
            message(FATAL_ERROR "VCS AVX fallback unit is missing: ${VCS_UNIT_SOURCE}")
        endif()
        list(APPEND VCS_MSVC_AVX_FALLBACK_SOURCES "${VCS_UNIT_SOURCE}")
    endforeach()
    set_property(SOURCE ${VCS_MSVC_AVX_FALLBACK_SOURCES} APPEND PROPERTY
        COMPILE_OPTIONS "/arch:AVX")
endif()

set(PSPRECOMP_HOST_OPT_LEVEL "2" CACHE STRING
    "Optimization level for the PSP host implementation (0, 1, 2 or 3)")
set_property(CACHE PSPRECOMP_HOST_OPT_LEVEL PROPERTY STRINGS 0 1 2 3)
if(NOT PSPRECOMP_HOST_OPT_LEVEL MATCHES "^[0-3]$")
    message(FATAL_ERROR "PSPRECOMP_HOST_OPT_LEVEL must be 0, 1, 2 or 3")
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties("${VCS_PROFILE_DIR}/host/vcs_profile.cpp" PROPERTIES
        COMPILE_OPTIONS "-O${PSPRECOMP_HOST_OPT_LEVEL}")
endif()

if(NOT WIN32)
    find_package(PNG REQUIRED)
    set_property(SOURCE "${VCS_PROFILE_DIR}/graphics/texture_replacements.cpp" APPEND PROPERTY INCLUDE_DIRECTORIES ${PNG_INCLUDE_DIRS})
    set_property(SOURCE "${VCS_PROFILE_DIR}/graphics/texture_replacements.cpp" APPEND PROPERTY COMPILE_DEFINITIONS PSPRECOMP_PNG_TEXTURES=1)
endif()

set(VCS_GPU_BACKEND_SOURCE graphics/ge_gpu_backend_dx12.cpp graphics/dx12_fsr.cpp)
if(NOT WIN32 OR VCS_WINDOWS_VULKAN_GE)
    include("${VCS_PROFILE_DIR}/cmake/VulkanBackend.cmake")
    set(VCS_GPU_BACKEND_SOURCE)
else()
    include("${VCS_PROFILE_DIR}/cmake/Dx12Upscalers.cmake")
    set_property(SOURCE graphics/ge_renderer.cpp graphics/vcs_draw_distance_patch.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS VCS_GE_DX12=1)
    set(VCS_GE_MODEL_DECODE_PATH "${VCS_PROFILE_DIR}/graphics/shaders/ge_model_decode.inc")
    set(VCS_GE_MODEL_HLSL_PATH "${VCS_PROFILE_DIR}/graphics/shaders/ge_model_dx12.hlsl")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${VCS_GE_MODEL_DECODE_PATH}" "${VCS_GE_MODEL_HLSL_PATH}")
    file(READ "${VCS_GE_MODEL_DECODE_PATH}" VCS_GE_MODEL_DECODE)
    file(READ "${VCS_GE_MODEL_HLSL_PATH}" VCS_GE_MODEL_HLSL)
    string(REPLACE "#include \"ge_model_decode.inc\"" "${VCS_GE_MODEL_DECODE}"
        VCS_GE_MODEL_HLSL "${VCS_GE_MODEL_HLSL}")
    configure_file("${VCS_PROFILE_DIR}/graphics/dx12_ge_model_shader.hpp.in"
        "${CMAKE_CURRENT_BINARY_DIR}/dx12_ge_model_shader.hpp" @ONLY)
    set(VCS_FSR1_DIR "${VCS_PROFILE_DIR}/third_party/fsr1")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${VCS_FSR1_DIR}/ffx_a.h" "${VCS_FSR1_DIR}/ffx_fsr1.h")
    # AMD's headers exceed MSVC's limit for a single C++ string literal.
    file(READ "${VCS_FSR1_DIR}/ffx_a.h" VCS_FSR1_PORTABILITY_HLSL HEX)
    file(READ "${VCS_FSR1_DIR}/ffx_fsr1.h" VCS_FSR1_FILTERS_HLSL HEX)
    string(REPEAT "[0-9a-f][0-9a-f]" 16 VCS_FSR1_BYTE_ROW)
    foreach(header VCS_FSR1_PORTABILITY_HLSL VCS_FSR1_FILTERS_HLSL)
        string(REGEX REPLACE "(${VCS_FSR1_BYTE_ROW})" "\\1\n" ${header} "${${header}}")
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " ${header} "${${header}}")
    endforeach()
    configure_file("${VCS_PROFILE_DIR}/graphics/dx12_fsr_shader.hpp.in"
        "${CMAKE_CURRENT_BINARY_DIR}/dx12_fsr_shader.hpp" @ONLY)
    set_property(SOURCE graphics/ge_gpu_backend_dx12.cpp APPEND PROPERTY
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_BINARY_DIR}")
endif()
if(TARGET vcs_vulkan)
    set(VCS_HDR_POST_SOURCE)
else()
    set(VCS_HDR_POST_SOURCE graphics/vcs_hdr_post_dx12_stub.cpp)
endif()
if(WIN32)
    set(VCS_WINDOW_SOURCE host/display_window.cpp host/windows_pause_menu.cpp)
    set(VCS_DEFAULT_CONFIG config/VCSNative.ini)
    set(VCS_DEFAULT_SHADER_CONFIG config/ProperShaders.ini)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(VCS_SDL REQUIRED IMPORTED_TARGET sdl2)
    add_library(vcs_graphics_ui STATIC
        graphics/graphics_settings_sdl.cpp
        third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
        third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
        third_party/imgui/backends/imgui_impl_sdl2.cpp
        third_party/imgui/backends/imgui_impl_sdlrenderer2.cpp)
    target_include_directories(vcs_graphics_ui PRIVATE host graphics third_party/imgui third_party/imgui/backends)
    target_link_libraries(vcs_graphics_ui PRIVATE PkgConfig::VCS_SDL)
    set(VCS_WINDOW_SOURCE host/display_window_sdl.cpp)
    set(VCS_DEFAULT_CONFIG config/VCSNative.sdl.ini)
    set(VCS_DEFAULT_SHADER_CONFIG config/ProperShaders.sdl.ini)
    set_property(SOURCE host/display_window_sdl.cpp host/audio_output.cpp
        APPEND PROPERTY INCLUDE_DIRECTORIES ${VCS_SDL_INCLUDE_DIRS})
    set_property(SOURCE host/audio_output.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS PSPRECOMP_USE_SDL=1)
endif()
set(VCS_HOST_SOURCES
    host/vcs_bootstrap_paths.cpp
    host/vcs_legacy_settings.cpp
    host/vcs_profile.cpp
    host/vcs_native_fast_paths.cpp
    graphics/framebuffer_capture.cpp
    ${VCS_WINDOW_SOURCE}
    host/audio_output.cpp
    host/vcs_config.cpp
    graphics/graphics_settings.cpp
    graphics/graphics_settings_runtime.cpp
    host/vcs_camera_input.cpp
    host/vcs_vehicle_input.cpp
    graphics/vcs_fps_overlay.cpp
    graphics/texture_replacements.cpp
    host/vcs_media_decoder.cpp
    graphics/vcs_project2dfx.cpp
    graphics/vcs_project2dfx_lights.cpp
    graphics/vcs_world_streaming.cpp
    graphics/vcs_world_lod.cpp
    graphics/vcs_draw_distance_patch.cpp
    host/vcs_runtime_log.cpp
    ${VCS_HDR_POST_SOURCE}
    graphics/ge_renderer.cpp
    ${VCS_GPU_BACKEND_SOURCE}
    graphics/dx12_presenter.cpp
)

# A locally prepared PSP_GAME may already be the contents of assets/game.
set(VCS_PSP_GAME_DIR "${VCS_PROFILE_DIR}/assets/game/PSP_GAME")
# Cross tests run against the target's existing nested installation.
if(NOT CMAKE_CROSSCOMPILING AND NOT IS_DIRECTORY "${VCS_PSP_GAME_DIR}/USRDIR"
        AND IS_DIRECTORY "${VCS_PROFILE_DIR}/assets/game/USRDIR")
    set(VCS_PSP_GAME_DIR "${VCS_PROFILE_DIR}/assets/game")
endif()
add_subdirectory(patches)

function(vcs_target_common target)
    target_include_directories(${target} PRIVATE
        "${VCS_PROFILE_DIR}/host" "${VCS_PROFILE_DIR}/graphics"
        "${VCS_PROFILE_DIR}/game/generated")
    target_link_libraries(${target} PRIVATE psprecomp_core vcs_patches ${CMAKE_DL_LIBS})
    if(WIN32)
        target_include_directories(${target} PRIVATE
            "${VCS_PROFILE_DIR}/third_party/ffmpeg/include")
        foreach(VCS_FFMPEG_LIB avcodec avformat avutil swresample swscale)
            target_link_libraries(${target} PRIVATE
                "${VCS_PROFILE_DIR}/third_party/ffmpeg/lib/${VCS_FFMPEG_LIB}.lib")
        endforeach()
        target_link_libraries(${target} PRIVATE winmm d3d12 dxgi d3dcompiler dxguid)
        target_link_libraries(${target} PRIVATE windowscodecs)
        if(TARGET vcs_vulkan)
            target_link_libraries(${target} PRIVATE vcs_vulkan)
        endif()
    else()
        # Use headers and libraries from the same installation. The bundled
        # Windows FFmpeg 7 headers are not ABI-compatible with FFmpeg 8 on macOS.
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(VCS_FFMPEG REQUIRED IMPORTED_TARGET
            libavcodec libavformat libavutil libswresample libswscale)
        target_link_libraries(${target} PRIVATE PkgConfig::VCS_FFMPEG)
        target_link_libraries(${target} PRIVATE ${VCS_SDL_LINK_LIBRARIES})
        target_link_libraries(${target} PRIVATE vcs_vulkan vcs_graphics_ui)
        target_link_libraries(${target} PRIVATE ${PNG_LIBRARIES})
    endif()
    psprecomp_enable_host_avx(${target})
endfunction()


function(vcs_set_runtime_output target)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
endfunction()

set(VCS_APP_RESOURCES)
if(WIN32)
    enable_language(RC)
    # Compile the resource without the game's C++ include paths. MinGW's
    # resource preprocessor breaks on those paths when the checkout has spaces.
    add_library(vcs_menu_font OBJECT resources/menu_font.rc)
    list(APPEND VCS_APP_RESOURCES $<TARGET_OBJECTS:vcs_menu_font>)
    set_property(SOURCE resources/menu_font.rc PROPERTY OBJECT_DEPENDS
        "${VCS_PROFILE_DIR}/resources/pricedow.ttf;${VCS_PROFILE_DIR}/resources/pricedow-license.html")
endif()
if(WIN32 AND NOT MINGW)
    list(APPEND VCS_APP_RESOURCES resources/VCSNative.rc)
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
if(PSPRECOMP_BUILD_PROFILE_TESTS)
    add_test(NAME vcs_import_game_tests COMMAND "${Python3_EXECUTABLE}"
        "${VCS_PROFILE_DIR}/tests/import_game_tests.py")
endif()
set(VCS_BOOT_IMAGE_CPP "${CMAKE_CURRENT_BINARY_DIR}/game_initial_memory.cpp")
add_custom_command(OUTPUT "${VCS_BOOT_IMAGE_CPP}"
    COMMAND "${Python3_EXECUTABLE}" "${VCS_PROFILE_DIR}/tools/embed_boot_image.py"
        "${VCS_PROFILE_DIR}/game/bootstrap" "${VCS_BOOT_IMAGE_CPP}"
    DEPENDS tools/embed_boot_image.py game/bootstrap/initial-memory.bin game/bootstrap/metadata.json
    VERBATIM)
add_library(vcs_boot_image STATIC host/vcs_boot_image.cpp "${VCS_BOOT_IMAGE_CPP}")
target_include_directories(vcs_boot_image PUBLIC "${VCS_PROFILE_DIR}/host")
target_link_libraries(vcs_boot_image PUBLIC psprecomp_core)

add_executable(VCSNative
    ${VCS_APP_RESOURCES}
    host/vcs_pc_input_patch.cpp
    graphics/vcs_eu_world.cpp
    patches/population_spawn_visibility.cpp
    host/main.cpp
    ${VCS_HOST_SOURCES}
    ${VCS_GENERATED}
)
vcs_target_common(VCSNative)
target_link_libraries(VCSNative PRIVATE vcs_boot_image)
if(TARGET vcs_vulkan)
    vcs_stage_upscalers(VCSNative)
elseif(WIN32)
    vcs_stage_dx12_upscalers(VCSNative)
endif()
vcs_set_runtime_output(VCSNative)
if(WIN32 AND TARGET vcs_vulkan)
    add_executable(VCSLauncher WIN32 host/windows_launcher.cpp)
    target_include_directories(VCSLauncher PRIVATE $<TARGET_PROPERTY:Vulkan::Vulkan,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(VCSLauncher PRIVATE dxgi dxguid user32 gdi32)
    if(MINGW)
        target_link_options(VCSLauncher PRIVATE -static)
    endif()
    vcs_set_runtime_output(VCSLauncher)
endif()
if(APPLE)
    target_link_options(VCSNative PRIVATE "-Wl,-stack_size,0x4000000")
endif()
if(MSVC)
    # /Ob3 must stay off the target: target_compile_options lands in the vcxproj
    # AdditionalOptions, which cl.exe sees *after* the per-source
    # InlineFunctionExpansion, so a target-wide /Ob3 silently overrides the
    # /Ob${PSPRECOMP_GENERATED_INLINE_LEVEL} set on the generated corpus above
    # (MSVC reports this as "D9025: overriding '/Ob0' with '/Ob3'").  Apply it to
    # the host sources only.
    target_compile_options(VCSNative PRIVATE ${PSPRECOMP_MSVC_MP_FLAG})
    set_source_files_properties(host/main.cpp ${VCS_HOST_SOURCES}
        DIRECTORY "${VCS_PROFILE_DIR}" PROPERTIES COMPILE_OPTIONS
        "$<$<CONFIG:Release>:/Ob3>;$<$<CONFIG:RelWithDebInfo>:/Ob3>")
    target_link_options(VCSNative PRIVATE /STACK:67108864)
    if(PSPRECOMP_LTO)
        # Make the otherwise silent LTCG phase visible in the console.
        target_link_options(VCSNative PRIVATE /LTCG:STATUS /INCREMENTAL:NO)
        if(NOT PSPRECOMP_MSVC_CGTHREADS STREQUAL "0")
            target_link_options(VCSNative PRIVATE "/CGTHREADS:${PSPRECOMP_MSVC_CGTHREADS}")
        endif()
    endif()
endif()

if(WIN32)
    add_custom_command(TARGET VCSNative POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${VCS_PROFILE_DIR}/third_party/ffmpeg/bin" "$<TARGET_FILE_DIR:VCSNative>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${VCS_PROFILE_DIR}/third_party/ffmpeg/COPYING.LGPLv2.1"
            "$<TARGET_FILE_DIR:VCSNative>/COPYING.LGPLv2.1")
endif()
if(PSPRECOMP_BUILD_PROFILE_TESTS)
    if(NOT PSPRECOMP_BUILD_TESTS)
        enable_testing()
    endif()
    set(VCS_TEST_BOOT_METADATA "${VCS_PROFILE_DIR}/game/bootstrap/metadata.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${VCS_TEST_BOOT_METADATA}")
    file(READ "${VCS_TEST_BOOT_METADATA}" VCS_TEST_BOOT_JSON)
    string(JSON VCS_TEST_GAME GET "${VCS_TEST_BOOT_JSON}" game)
    # Exercise the actual generated function, keeping its complete control-flow
    # graph: reducing it changes instruction selection and can hide the bug.
    # Foreign AOT entries are unreachable with chaining disabled; abort if that
    # assumption changes instead of silently succeeding through a stub.
    set(VCS_AOT_RESUME_SOURCE "${VCS_PROFILE_DIR}/game/generated/generated_unit_0143.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${VCS_AOT_RESUME_SOURCE}")
    file(READ "${VCS_AOT_RESUME_SOURCE}" VCS_AOT_RESUME_CODE)
    # Each revision exercises a registered continuation after a foreign call
    # in the same large generated unit.
    if(VCS_TEST_GAME STREQUAL "ULES00502 1.02")
        set(VCS_AOT_RESUME_ADDRESS 08A433A4)
        set(VCS_AOT_RESUME_NEXT_PC 0x08B20D78u)
        set(VCS_AOT_RESUME_NEXT_ARG 0x3E4CCCCDu)
    elseif(VCS_TEST_GAME STREQUAL "ULUS10160 1.03")
        set(VCS_AOT_RESUME_ADDRESS 08A41600)
        set(VCS_AOT_RESUME_NEXT_PC 0x0890043Cu)
        set(VCS_AOT_RESUME_NEXT_ARG 0x46u)
    else()
        message(FATAL_ERROR "No AOT resume fixture for ${VCS_TEST_GAME}")
    endif()
    string(FIND "${VCS_AOT_RESUME_CODE}" "L_${VCS_AOT_RESUME_ADDRESS}:" VCS_AOT_RESUME_LABEL)
    if(VCS_AOT_RESUME_LABEL EQUAL -1)
        message(FATAL_ERROR "Generated unit 0143 is missing the AOT resume site for ${VCS_TEST_GAME}")
    endif()
    string(REGEX MATCHALL "recomp_unit_[0-9]+_entry" VCS_AOT_RESUME_ENTRIES "${VCS_AOT_RESUME_CODE}")
    list(REMOVE_DUPLICATES VCS_AOT_RESUME_ENTRIES)
    list(REMOVE_ITEM VCS_AOT_RESUME_ENTRIES recomp_unit_0143_entry)
    set(VCS_AOT_RESUME_STUBS "#include \"psprecomp/runtime.hpp\"\n#include <cstdlib>\nnamespace psprecomp {\n")
    foreach(VCS_AOT_ENTRY IN LISTS VCS_AOT_RESUME_ENTRIES)
        string(APPEND VCS_AOT_RESUME_STUBS
            "void ${VCS_AOT_ENTRY}(Runtime&, AllegrexContext&, std::uint16_t, GuestMemory::AotFastView&) { std::abort(); }\n")
    endforeach()
    string(APPEND VCS_AOT_RESUME_STUBS "}\n")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/aot_resume_stubs.cpp" CONTENT "${VCS_AOT_RESUME_STUBS}")
    add_executable(vcs_aot_resume_tests tests/aot_resume_tests.cpp
        "${VCS_AOT_RESUME_SOURCE}" "${CMAKE_CURRENT_BINARY_DIR}/aot_resume_stubs.cpp")
    target_include_directories(vcs_aot_resume_tests PRIVATE game/generated)
    target_compile_definitions(vcs_aot_resume_tests PRIVATE
        VCS_AOT_RESUME_PC=0x${VCS_AOT_RESUME_ADDRESS}u
        VCS_AOT_RESUME_NEXT_PC=${VCS_AOT_RESUME_NEXT_PC}
        VCS_AOT_RESUME_NEXT_ARG=${VCS_AOT_RESUME_NEXT_ARG})
    target_link_libraries(vcs_aot_resume_tests PRIVATE psprecomp_core)
    add_test(NAME vcs_aot_resume_tests COMMAND vcs_aot_resume_tests)
    set_tests_properties(vcs_aot_resume_tests PROPERTIES
        ENVIRONMENT "PSPRECOMP_NO_CHAIN=1" TIMEOUT 30)

    # Run the unmodified AOT camera caller and model visibility routines. This
    # catches a hook registered at a local goto label and tests actual culling.
    if(VCS_TEST_GAME STREQUAL "ULES00502 1.02")
        set(VCS_DISTANCE_TEST_SOURCE tests/draw_distance_pal_tests.cpp)
        set(VCS_DISTANCE_AOT_SOURCES game/generated/generated_unit_0136.cpp
            game/generated/generated_unit_0080.cpp)
        if(WIN32 AND NOT VCS_WINDOWS_VULKAN_GE)
            set_property(SOURCE tests/draw_distance_pal_tests.cpp APPEND PROPERTY COMPILE_DEFINITIONS VCS_GE_DX12=1)
        endif()
    else()
        set(VCS_DISTANCE_TEST_SOURCE tests/draw_distance_tests.cpp)
        set(VCS_DISTANCE_AOT_SOURCES game/generated/generated_unit_0076.cpp game/generated/generated_unit_0080.cpp
            game/generated/generated_unit_0136.cpp game/generated/generated_unit_0170.cpp)
    endif()
    set(VCS_DISTANCE_ENTRIES "")
    set(VCS_DISTANCE_LOCAL_ENTRIES "")
    foreach(VCS_DISTANCE_SOURCE IN LISTS VCS_DISTANCE_AOT_SOURCES)
        get_filename_component(VCS_DISTANCE_UNIT "${VCS_DISTANCE_SOURCE}" NAME_WE)
        string(REPLACE "generated_unit_" "recomp_unit_" VCS_DISTANCE_UNIT "${VCS_DISTANCE_UNIT}")
        list(APPEND VCS_DISTANCE_LOCAL_ENTRIES "${VCS_DISTANCE_UNIT}_entry")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${VCS_PROFILE_DIR}/${VCS_DISTANCE_SOURCE}")
        file(READ "${VCS_PROFILE_DIR}/${VCS_DISTANCE_SOURCE}" VCS_DISTANCE_CODE)
        string(REGEX MATCHALL "recomp_unit_[0-9]+_entry" VCS_DISTANCE_FOUND "${VCS_DISTANCE_CODE}")
        list(APPEND VCS_DISTANCE_ENTRIES ${VCS_DISTANCE_FOUND})
    endforeach()
    list(REMOVE_DUPLICATES VCS_DISTANCE_ENTRIES)
    list(REMOVE_ITEM VCS_DISTANCE_ENTRIES ${VCS_DISTANCE_LOCAL_ENTRIES})
    set(VCS_DISTANCE_STUBS "#include \"psprecomp/runtime.hpp\"\n#include <cstdlib>\nnamespace psprecomp {\n")
    foreach(VCS_DISTANCE_ENTRY IN LISTS VCS_DISTANCE_ENTRIES)
        string(APPEND VCS_DISTANCE_STUBS "void ${VCS_DISTANCE_ENTRY}(Runtime&, AllegrexContext&, std::uint16_t, GuestMemory::AotFastView&) { std::abort(); }\n")
    endforeach()
    string(APPEND VCS_DISTANCE_STUBS "}\n")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/distance_stubs.cpp" CONTENT "${VCS_DISTANCE_STUBS}")
    add_executable(vcs_world_streaming_tests tests/world_streaming_tests.cpp graphics/vcs_world_streaming.cpp)
    target_include_directories(vcs_world_streaming_tests PRIVATE graphics)
    target_link_libraries(vcs_world_streaming_tests PRIVATE psprecomp_core)
    add_test(NAME vcs_world_streaming_tests COMMAND vcs_world_streaming_tests)
    if(WIN32 AND NOT VCS_WINDOWS_VULKAN_GE)
        add_executable(vcs_disc_preload_tests tests/disc_preload_tests.cpp)
        target_include_directories(vcs_disc_preload_tests PRIVATE host)
        add_test(NAME vcs_disc_preload_tests COMMAND vcs_disc_preload_tests)
    endif()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME vcs_world_streaming_data_tests COMMAND "${Python3_EXECUTABLE}"
        "${VCS_PROFILE_DIR}/tests/world_streaming_data_tests.py")

    add_executable(vcs_draw_distance_tests ${VCS_DISTANCE_TEST_SOURCE} ${VCS_DISTANCE_AOT_SOURCES}
        "${CMAKE_CURRENT_BINARY_DIR}/distance_stubs.cpp" graphics/vcs_draw_distance_patch.cpp
        host/vcs_config.cpp host/vcs_camera_input.cpp host/vcs_vehicle_input.cpp)
    target_include_directories(vcs_draw_distance_tests PRIVATE game/generated host graphics)
    target_link_libraries(vcs_draw_distance_tests PRIVATE psprecomp_core)
    add_test(NAME vcs_draw_distance_tests COMMAND vcs_draw_distance_tests)
    set_tests_properties(vcs_draw_distance_tests PROPERTIES TIMEOUT 30)

    add_executable(vcs_world_lod_tests tests/world_lod_tests.cpp graphics/vcs_world_lod.cpp
        host/vcs_config.cpp host/vcs_camera_input.cpp host/vcs_vehicle_input.cpp)
    target_include_directories(vcs_world_lod_tests PRIVATE host graphics)
    target_link_libraries(vcs_world_lod_tests PRIVATE psprecomp_core)
    add_test(NAME vcs_world_lod_tests COMMAND vcs_world_lod_tests)
    add_test(NAME vcs_world_catalog_tests COMMAND "${Python3_EXECUTABLE}"
        "${VCS_PROFILE_DIR}/tests/world_catalog_tests.py")
    add_test(NAME vcs_packaging_tests COMMAND "${Python3_EXECUTABLE}"
        "${VCS_PROFILE_DIR}/tests/packaging_tests.py")
    if(NOT CMAKE_CROSSCOMPILING)
        add_test(NAME vcs_launch_tests COMMAND "${Python3_EXECUTABLE}" -B
            "${VCS_PROFILE_DIR}/tests/launch_tests.py")
    endif()
    if(WIN32 AND Python3_VERSION VERSION_GREATER_EQUAL "3.10")
        add_test(NAME vcs_windows_frame_pacing_tests COMMAND "${Python3_EXECUTABLE}" -B
            "${VCS_PROFILE_DIR}/tests/windows_frame_pacing_tests.py")
    endif()

    add_executable(vcs_profile_tests tests/vcs_profile_tests.cpp ${VCS_HOST_SOURCES})
    vcs_target_common(vcs_profile_tests)
    if(TARGET vcs_vulkan)
        target_compile_definitions(vcs_profile_tests PRIVATE VCS_TEST_VULKAN_GE=1)
        add_test(NAME vcs_ge_raw_model_tests COMMAND vcs_profile_tests --ge-raw-model)
    endif()
    vcs_set_runtime_output(vcs_profile_tests)
    add_test(NAME vcs_profile_tests COMMAND vcs_profile_tests)
    add_test(NAME vcs_savedata_tests COMMAND vcs_profile_tests --savedata)
    if(WIN32)
        add_test(NAME vcs_windows_display_shutdown_tests COMMAND "${Python3_EXECUTABLE}" -B
            "${VCS_PROFILE_DIR}/tests/windows_display_shutdown_tests.py" "$<TARGET_FILE:vcs_profile_tests>")
        set_tests_properties(vcs_windows_display_shutdown_tests PROPERTIES TIMEOUT 35)
    endif()

    add_executable(vcs_atrac_stream_tests tests/atrac_stream_tests.cpp ${VCS_HOST_SOURCES})
    vcs_target_common(vcs_atrac_stream_tests)
    vcs_set_runtime_output(vcs_atrac_stream_tests)
    add_test(NAME vcs_atrac_metadata_tests COMMAND vcs_atrac_stream_tests)
    # The disc dump is optional/private; synthetic metadata tests always run.
    foreach(clip NEWS_1 NEWS_2 CROWD CONSTRUCTION)
        set(atrac_fixture "${VCS_PSP_GAME_DIR}/USRDIR/AUDIO/MUSIC/${clip}.AT3")
        if(EXISTS "${atrac_fixture}" AND NOT CMAKE_CROSSCOMPILING)
            add_test(NAME vcs_atrac_${clip}_tests COMMAND vcs_atrac_stream_tests "${atrac_fixture}")
        endif()
    endforeach()

    add_executable(vcs_config_tests
        tests/vcs_config_tests.cpp
        host/vcs_config.cpp
        host/vcs_camera_input.cpp
        host/vcs_vehicle_input.cpp)
    target_include_directories(vcs_config_tests PRIVATE host graphics)
    add_test(NAME vcs_config_tests COMMAND vcs_config_tests)

    add_executable(vcs_graphics_settings_tests tests/graphics_settings_tests.cpp
        graphics/graphics_settings.cpp host/vcs_config.cpp graphics/vcs_draw_distance_patch.cpp
        host/vcs_camera_input.cpp host/vcs_vehicle_input.cpp)
    target_include_directories(vcs_graphics_settings_tests PRIVATE host graphics)
    target_link_libraries(vcs_graphics_settings_tests PRIVATE psprecomp_core)
    add_test(NAME vcs_graphics_settings_tests COMMAND vcs_graphics_settings_tests)
    if(WIN32)
        add_executable(vcs_windows_pause_menu_tests tests/windows_pause_menu_tests.cpp
            host/windows_pause_menu.cpp $<TARGET_OBJECTS:vcs_menu_font>)
        target_include_directories(vcs_windows_pause_menu_tests PRIVATE host graphics)
        target_link_libraries(vcs_windows_pause_menu_tests PRIVATE user32 gdi32)
        add_test(NAME vcs_windows_pause_menu_tests COMMAND vcs_windows_pause_menu_tests)
    endif()

    add_executable(audio_resampler_tests tests/audio_resampler_tests.cpp)
    target_include_directories(audio_resampler_tests PRIVATE host graphics)
    add_test(NAME audio_resampler_tests COMMAND audio_resampler_tests)

    add_executable(vcs_bootstrap_paths_tests
        tests/vcs_bootstrap_paths_tests.cpp host/vcs_bootstrap_paths.cpp)
    target_include_directories(vcs_bootstrap_paths_tests PRIVATE host graphics)
    target_link_libraries(vcs_bootstrap_paths_tests PRIVATE psprecomp_core)
    add_test(NAME vcs_bootstrap_paths_tests COMMAND vcs_bootstrap_paths_tests)
    add_executable(vcs_boot_image_tests tests/boot_image_tests.cpp)
    target_link_libraries(vcs_boot_image_tests PRIVATE vcs_boot_image)
    add_test(NAME vcs_boot_image_tests COMMAND vcs_boot_image_tests)
    if(EXISTS "${VCS_PSP_GAME_DIR}/SYSDIR/EBOOT_DECRYPTED.ELF")
        add_test(NAME vcs_boot_image_reference_tests COMMAND vcs_boot_image_tests
            "${VCS_PSP_GAME_DIR}/SYSDIR/EBOOT_DECRYPTED.ELF")
    endif()
    add_executable(vcs_texture_tests tests/texture_replacement_tests.cpp
        graphics/texture_replacements.cpp graphics/graphics_settings.cpp host/vcs_config.cpp
        host/vcs_camera_input.cpp host/vcs_vehicle_input.cpp)
    target_include_directories(vcs_texture_tests PRIVATE host graphics)
    target_link_libraries(vcs_texture_tests PRIVATE psprecomp_core)
    if(WIN32)
        target_link_libraries(vcs_texture_tests PRIVATE windowscodecs ole32 uuid)
    else()
        target_link_libraries(vcs_texture_tests PRIVATE ${PNG_LIBRARIES})
    endif()
    add_test(NAME vcs_texture_tests COMMAND vcs_texture_tests)
    if(NOT WIN32)
        add_executable(vcs_graphics_panel_tests tests/graphics_panel_tests.cpp
            graphics/graphics_settings.cpp host/vcs_config.cpp
            host/vcs_camera_input.cpp host/vcs_vehicle_input.cpp)
        target_include_directories(vcs_graphics_panel_tests PRIVATE host graphics third_party/imgui third_party/imgui/backends ${VCS_SDL_INCLUDE_DIRS})
        target_link_libraries(vcs_graphics_panel_tests PRIVATE vcs_graphics_ui psprecomp_core ${VCS_SDL_LINK_LIBRARIES})
        add_test(NAME vcs_graphics_panel_tests COMMAND vcs_graphics_panel_tests)
        add_executable(vcs_sdl_host_tests tests/sdl_host_tests.cpp
            host/display_window_sdl.cpp host/audio_output.cpp
            graphics/framebuffer_capture.cpp host/vcs_config.cpp graphics/graphics_settings.cpp
            host/vcs_camera_input.cpp host/vcs_vehicle_input.cpp)
        vcs_target_common(vcs_sdl_host_tests)
        target_include_directories(vcs_sdl_host_tests PRIVATE ${VCS_SDL_INCLUDE_DIRS})
        add_test(NAME vcs_sdl_host_tests COMMAND vcs_sdl_host_tests)
    endif()
endif()
