cmake_minimum_required(VERSION 3.22)
project(pico_xr_host LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Paths to repo-level third_party/OpenXR-SDK and android/ipc
get_filename_component(ANDROID_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(REPO_ROOT "${ANDROID_ROOT}/.." ABSOLUTE)
set(OPENXR_SDK_DIR "${REPO_ROOT}/third_party/OpenXR-SDK")

# Build Khronos OpenXR-SDK loader cleanly from source (Apache-2.0)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
set(BUILD_LOADER ON CACHE BOOL "" FORCE)
set(DYNAMIC_LOADER ON CACHE BOOL "" FORCE)
set(BUILD_WITH_ANDROID_ENVVARS OFF CACHE BOOL "" FORCE)
add_subdirectory("${OPENXR_SDK_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/openxr_sdk" EXCLUDE_FROM_ALL)

# Android native_app_glue from NDK
add_library(native_app_glue STATIC
    "${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c"
)
target_include_directories(native_app_glue PUBLIC
    "${ANDROID_NDK}/sources/android/native_app_glue"
)

# Shared IPC / math / skeleton library
add_library(pico_xr_ipc STATIC
    "${ANDROID_ROOT}/ipc/pico_xr_ipc.c"
    "${ANDROID_ROOT}/ipc/pico_pose_math.c"
    "${ANDROID_ROOT}/ipc/pico_hand_skeleton.c"
)
target_include_directories(pico_xr_ipc PUBLIC "${ANDROID_ROOT}/ipc")

# Compile Host Soft-AA Vulkan GLSL shaders -> embedded SPIR-V header at build time
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(GLSLC_EXECUTABLE
    NAMES glslc
    HINTS
        "${ANDROID_NDK}/shader-tools/darwin-x86_64"
        "${ANDROID_NDK}/shader-tools/darwin-arm64"
        "${ANDROID_NDK}/shader-tools/linux-x86_64"
        "${ANDROID_NDK}/shader-tools/windows-x86_64"
)
if(NOT GLSLC_EXECUTABLE)
    message(FATAL_ERROR "glslc not found (expected under ANDROID_NDK/shader-tools)")
endif()

set(SOFT_AA_VERT_GLSL "${CMAKE_CURRENT_SOURCE_DIR}/shaders/soft_aa.vert")
set(SOFT_AA_FRAG_GLSL "${CMAKE_CURRENT_SOURCE_DIR}/shaders/soft_aa.frag")
set(SOFT_AA_VERT_SPV  "${CMAKE_CURRENT_BINARY_DIR}/soft_aa.vert.spv")
set(SOFT_AA_FRAG_SPV  "${CMAKE_CURRENT_BINARY_DIR}/soft_aa.frag.spv")
set(SOFT_AA_SPV_H     "${CMAKE_CURRENT_BINARY_DIR}/soft_aa_spv.h")

add_custom_command(
    OUTPUT "${SOFT_AA_VERT_SPV}"
    COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${SOFT_AA_VERT_GLSL}" -o "${SOFT_AA_VERT_SPV}"
    DEPENDS "${SOFT_AA_VERT_GLSL}"
    COMMENT "Compiling soft_aa.vert -> SPIR-V"
)
add_custom_command(
    OUTPUT "${SOFT_AA_FRAG_SPV}"
    COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${SOFT_AA_FRAG_GLSL}" -o "${SOFT_AA_FRAG_SPV}"
    DEPENDS "${SOFT_AA_FRAG_GLSL}"
    COMMENT "Compiling soft_aa.frag -> SPIR-V"
)
add_custom_command(
    OUTPUT "${SOFT_AA_SPV_H}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/gen_spv_header.py"
            "${SOFT_AA_VERT_SPV}" "${SOFT_AA_FRAG_SPV}" "${SOFT_AA_SPV_H}"
    DEPENDS "${SOFT_AA_VERT_SPV}" "${SOFT_AA_FRAG_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/gen_spv_header.py"
    COMMENT "Generating soft_aa_spv.h"
)

# Bionic OpenXR Host shared library loaded by NativeActivity
add_library(pico_xr_host SHARED
    host_main.cpp
    xr_session.cpp
    vk_compositor.cpp
    audio_consumer.cpp
    "${SOFT_AA_SPV_H}"
)

# Prevent linker from stripping ANativeActivity_onCreate
set_target_properties(pico_xr_host PROPERTIES
    LINK_FLAGS "-u ANativeActivity_onCreate"
)

if(NOT DEFINED PLYX_DEBUG_APK)
    set(PLYX_DEBUG_APK 0)
endif()
target_compile_definitions(pico_xr_host PRIVATE PLYX_DEBUG_APK=${PLYX_DEBUG_APK})

target_include_directories(pico_xr_host PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}"
    "${ANDROID_ROOT}/ipc"
    "${OPENXR_SDK_DIR}/include"
)

target_link_libraries(pico_xr_host PRIVATE
    pico_xr_ipc
    native_app_glue
    openxr_loader
    vulkan
    aaudio
    android
    log
    m
)
