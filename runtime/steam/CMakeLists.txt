cmake_minimum_required(VERSION 3.20)
project(s1_gbe_steam_api LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(GBE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../third_party/gbe_fork" CACHE PATH "Path to gbe_fork source")
set(S1_DEPS_PREFIX "${CMAKE_CURRENT_LIST_DIR}/../../build/runtime/steam_work/install/aarch64" CACHE PATH "Cross-compiled deps prefix")
set(S1_PROTO_GEN_DIR "${CMAKE_CURRENT_LIST_DIR}/../../build/runtime/steam_work/proto_gen" CACHE PATH "Generated protobuf sources dir")
set(S1_EXPORTS_MAP "${CMAKE_CURRENT_LIST_DIR}/exports.map" CACHE FILEPATH "Linker version script")
set(EMU_BUILD_STRING "pico-s1-gbe" CACHE STRING "GBE build identifier")

# Gather gbe_fork sources (api_regular Linux offline single-player subset)
file(GLOB GBE_DLL_SRCS "${GBE_ROOT}/dll/*.cpp")
list(REMOVE_ITEM GBE_DLL_SRCS "${GBE_ROOT}/dll/wrap.cpp")

file(GLOB GBE_PROTO_SRCS
  "${S1_PROTO_GEN_DIR}/*.pb.cc"
  "${S1_PROTO_GEN_DIR}/tf2/*.pb.cc"
)

set(GBE_SRCS
  ${GBE_DLL_SRCS}
  ${GBE_PROTO_SRCS}
  "${GBE_ROOT}/libs/simpleini/ConvertUTF.c"
  "${GBE_ROOT}/crash_printer/linux.cpp"
  "${GBE_ROOT}/helpers/common_helpers.cpp"
  "${GBE_ROOT}/helpers/dbg_log.cpp"
)

add_library(steam_api SHARED ${GBE_SRCS})

set_target_properties(steam_api PROPERTIES
  PREFIX "lib"
  OUTPUT_NAME "steam_api"
  SONAME "libsteam_api.so"
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

target_compile_definitions(steam_api PRIVATE
  GNUC
  NDEBUG
  EMU_RELEASE_BUILD
  EMU_BUILD_LIB
  EMU_BUILD_STRING=${EMU_BUILD_STRING}
  UTF_CPP_CPLUSPLUS=201703L
  GBE_NO_CURL
  GBE_NO_SSQ
  GBE_NO_VOICECHAT
)

target_include_directories(steam_api PRIVATE
  "${GBE_ROOT}/dll"
  "${S1_PROTO_GEN_DIR}"
  "${GBE_ROOT}/libs"
  "${GBE_ROOT}/libs/utfcpp"
  "${GBE_ROOT}/helpers"
  "${GBE_ROOT}/crash_printer"
  "${GBE_ROOT}/sdk"
  "${GBE_ROOT}/overlay_experimental"
  "${S1_DEPS_PREFIX}/include"
)

target_compile_options(steam_api PRIVATE
  -O2
  -ffunction-sections
  -fdata-sections
  -fno-jump-tables
  -Wno-switch
  -Wno-deprecated-declarations
  $<$<COMPILE_LANGUAGE:CXX>:-fno-char8_t>
)

# Collect static dependency archives from S1_DEPS_PREFIX/lib
file(GLOB S1_ABSL_LIBS "${S1_DEPS_PREFIX}/lib/libabsl_*.a")
file(GLOB S1_UTF8_LIBS "${S1_DEPS_PREFIX}/lib/libutf8_*.a")

target_link_libraries(steam_api PRIVATE
  "-Wl,--start-group"
  "${S1_DEPS_PREFIX}/lib/libprotobuf.a"
  ${S1_ABSL_LIBS}
  ${S1_UTF8_LIBS}
  "${S1_DEPS_PREFIX}/lib/libmbedtls.a"
  "${S1_DEPS_PREFIX}/lib/libmbedx509.a"
  "${S1_DEPS_PREFIX}/lib/libmbedcrypto.a"
  "${S1_DEPS_PREFIX}/lib/libeverest.a"
  "${S1_DEPS_PREFIX}/lib/libp256m.a"
  "-Wl,--end-group"
  pthread
  dl
)

target_link_options(steam_api PRIVATE
  "-Wl,-soname,libsteam_api.so"
  "-Wl,--version-script=${S1_EXPORTS_MAP}"
  "-Wl,--gc-sections"
  "-Wl,--strip-all"
)
