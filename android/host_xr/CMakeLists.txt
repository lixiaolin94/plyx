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

# Bionic OpenXR Host shared library loaded by NativeActivity
add_library(pico_xr_host SHARED
    host_main.cpp
    xr_session.cpp
    vk_compositor.cpp
    audio_consumer.cpp
)

# Prevent linker from stripping ANativeActivity_onCreate
set_target_properties(pico_xr_host PROPERTIES
    LINK_FLAGS "-u ANativeActivity_onCreate"
)

target_include_directories(pico_xr_host PRIVATE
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
