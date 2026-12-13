cmake_minimum_required(VERSION 3.20)
project(screenshots_unchained VERSION 1.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
    file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}" SU_SRC_DIR_NATIVE)
    file(TO_NATIVE_PATH "${CMAKE_CURRENT_BINARY_DIR}" SU_BIN_DIR_NATIVE)
    add_compile_options(
        $<$<COMPILE_LANGUAGE:C,CXX>:/d1trimfile:${SU_SRC_DIR_NATIVE}>
        $<$<COMPILE_LANGUAGE:C,CXX>:/d1trimfile:${SU_BIN_DIR_NATIVE}>)
endif()

file(GLOB WIN_SDK_X64_DIRS "C:/Program Files (x86)/Windows Kits/10/bin/*/x64")
if(WIN_SDK_X64_DIRS)
    list(SORT WIN_SDK_X64_DIRS ORDER DESCENDING)
endif()

find_program(FXC_EXECUTABLE fxc
    HINTS
        "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}/x64"
        ${WIN_SDK_X64_DIRS}
    REQUIRED)

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GENERATED_DIR}")

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/su_version.h.in"
    "${GENERATED_DIR}/su_version.h"
    @ONLY)

set(SHADER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/viewfinder.hlsl")
set(GENERATED_SHADER_HEADERS)

function(compile_hlsl ENTRY PROFILE HEADER_NAME VAR_NAME)
    set(OUT_FILE "${GENERATED_DIR}/${HEADER_NAME}")
    add_custom_command(
        OUTPUT "${OUT_FILE}"
        COMMAND "${FXC_EXECUTABLE}" /nologo /Gis /T ${PROFILE} /E ${ENTRY} /O3 ${ARGN} /Fh "${OUT_FILE}" /Vn ${VAR_NAME} "${SHADER_SRC}"
        DEPENDS "${SHADER_SRC}"
        COMMENT "Compiling HLSL ${ENTRY} (${PROFILE})"
        VERBATIM)
    list(APPEND GENERATED_SHADER_HEADERS "${OUT_FILE}")
    set(GENERATED_SHADER_HEADERS "${GENERATED_SHADER_HEADERS}" PARENT_SCOPE)
endfunction()

compile_hlsl(VSFullscreen vs_5_0 vs_fullscreen.h kVSFullscreen)
compile_hlsl(PSViewfinderHDR10 ps_5_0 ps_viewfinder_hdr10.h kPSViewfinderHDR10)
compile_hlsl(PSViewfinderScRGB ps_5_0 ps_viewfinder_scrgb.h kPSViewfinderScRGB)
compile_hlsl(PSViewfinderSdrRepair ps_5_0 ps_viewfinder_sdr_repair.h kPSViewfinderSdrRepair)
compile_hlsl(PSCopyDepth ps_5_0 ps_copy_depth.h kPSCopyDepth /DSU_COPY_DEPTH=1)

add_library(minhook STATIC
    deps/minhook/src/buffer.c
    deps/minhook/src/hook.c
    deps/minhook/src/trampoline.c
    deps/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC deps/minhook/include)
target_compile_options(minhook PRIVATE /W0)

add_library(miniz STATIC deps/miniz/miniz.c)
target_include_directories(miniz PUBLIC deps/miniz)
target_compile_definitions(miniz PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(miniz PRIVATE /W0)

set(LIBJXL_ROOT "" CACHE PATH "Optional prebuilt static libjxl prefix (include + lib)")
option(SU_GIT_OPENSSL_FALLBACK "Force OpenSSL backend for Git FetchContent on Windows" OFF)

if(LIBJXL_ROOT)
    find_path(LIBJXL_INCLUDE_DIR jxl/encode.h HINTS "${LIBJXL_ROOT}/include" REQUIRED)
    find_library(LIBJXL_LIB jxl HINTS "${LIBJXL_ROOT}/lib" REQUIRED)
    find_library(LIBJXL_CMS_LIB jxl_cms HINTS "${LIBJXL_ROOT}/lib" REQUIRED)
    find_library(LIBJXL_HWY_LIB hwy HINTS "${LIBJXL_ROOT}/lib" REQUIRED)
    find_library(LIBJXL_BROTLIENC_LIB brotlienc HINTS "${LIBJXL_ROOT}/lib" REQUIRED)
    find_library(LIBJXL_BROTLIDEC_LIB brotlidec HINTS "${LIBJXL_ROOT}/lib" REQUIRED)
    find_library(LIBJXL_BROTLICOMMON_LIB brotlicommon HINTS "${LIBJXL_ROOT}/lib" REQUIRED)

    add_library(libjxl_static INTERFACE)
    target_include_directories(libjxl_static INTERFACE "${LIBJXL_INCLUDE_DIR}")
    target_compile_definitions(libjxl_static INTERFACE
        JXL_STATIC_DEFINE
        JXL_CMS_STATIC_DEFINE)
    target_link_libraries(libjxl_static INTERFACE
        ${LIBJXL_LIB}
        ${LIBJXL_CMS_LIB}
        ${LIBJXL_HWY_LIB}
        ${LIBJXL_BROTLIENC_LIB}
        ${LIBJXL_BROTLIDEC_LIB}
        ${LIBJXL_BROTLICOMMON_LIB})
else()
    include(FetchContent)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(JPEGXL_STATIC ON CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_TOOLS OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_DEVTOOLS OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_FUZZERS OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_DOXYGEN OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_MANPAGES OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_BENCHMARK OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_JNI OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_SJPEG OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_OPENEXR OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_SKCMS ON CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_TRANSCODE_JPEG OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_BOXES ON CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_VIEWERS OFF CACHE BOOL "" FORCE)
    set(JPEGXL_ENABLE_PLUGINS OFF CACHE BOOL "" FORCE)
    if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/_deps/libjxl-src")
        set(FETCHCONTENT_UPDATES_DISCONNECTED ON CACHE BOOL "" FORCE)
    endif()
    if(WIN32 AND SU_GIT_OPENSSL_FALLBACK AND NOT DEFINED ENV{GIT_CONFIG_COUNT})
        set(ENV{GIT_CONFIG_COUNT} "1")
        set(ENV{GIT_CONFIG_KEY_0} "http.sslBackend")
        set(ENV{GIT_CONFIG_VALUE_0} "openssl")
    endif()
    FetchContent_Declare(
        libjxl
        GIT_REPOSITORY https://github.com/libjxl/libjxl.git
        GIT_TAG 5a7da83447212fe4900fc29ce97430b881caa67e
        GIT_SHALLOW TRUE
        GIT_SUBMODULES third_party/brotli third_party/highway third_party/skcms
    )
    FetchContent_MakeAvailable(libjxl)
    add_library(libjxl_static INTERFACE)
    target_link_libraries(libjxl_static INTERFACE jxl jxl_cms)
endif()

add_library(screenshots_unchained SHARED
    src/main.cpp
    src/config.cpp
    src/hooks_core.cpp
    src/hooks_dxgi.cpp
    src/hooks_nvapi.cpp
    src/hooks_swapchain.cpp
    src/hotkey_input.cpp
    src/swapchain_upgrade.cpp
    src/depth_capture.cpp
    src/viewfinder.cpp
    src/capture.cpp
    src/encoders.cpp
    src/ui.cpp
    src/screenshots_unchained.rc
    ${GENERATED_SHADER_HEADERS})
set_source_files_properties(src/screenshots_unchained.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/bluenoise_512x256.rgba;${GENERATED_DIR}/su_version.h")
target_include_directories(screenshots_unchained PRIVATE
    include
    "${GENERATED_DIR}")
target_include_directories(screenshots_unchained SYSTEM PRIVATE
    deps/reshade/include
    deps/imgui
    deps/tinyexr)
target_link_libraries(screenshots_unchained PRIVATE minhook miniz libjxl_static dxgi shell32)
target_compile_definitions(screenshots_unchained PRIVATE
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    ImTextureID=ImU64)
target_compile_options(screenshots_unchained PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:/W4 /external:W0 /permissive- /utf-8 /EHsc /Gy $<$<CONFIG:Release>:/Zi>>
    $<$<COMPILE_LANGUAGE:C,CXX>:$<$<CONFIG:Release>:/guard:cf>>)
target_link_options(screenshots_unchained PRIVATE
    $<$<CONFIG:Release>:/DEBUG:FULL /OPT:REF /OPT:ICF /guard:cf /PDBALTPATH:screenshots_unchained.pdb>)
set_target_properties(screenshots_unchained PROPERTIES SUFFIX ".addon64")

add_executable(screenshots_unchained_tests
    tests/test_main.cpp
    tests/test_color_math.cpp
    tests/test_config_hotkeys.cpp
    tests/test_encoders_core.cpp
    tests/test_exr_and_depth.cpp
    tests/test_encoder_edges.cpp
    src/encoders.cpp
    src/config.cpp
    src/hotkey_input.cpp)
target_include_directories(screenshots_unchained_tests PRIVATE
    include
    "${GENERATED_DIR}")
target_include_directories(screenshots_unchained_tests SYSTEM PRIVATE
    deps/reshade/include
    deps/tinyexr)
target_link_libraries(screenshots_unchained_tests PRIVATE miniz libjxl_static)
target_compile_definitions(screenshots_unchained_tests PRIVATE
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    NOMINMAX
    WIN32_LEAN_AND_MEAN)
target_compile_options(screenshots_unchained_tests PRIVATE /W4 /external:W0 /permissive- /utf-8 /EHsc)

enable_testing()
add_test(NAME su_unit_tests COMMAND screenshots_unchained_tests)
