# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.20)
project(smooth-game-capture VERSION 1.0.0 LANGUAGES C CXX)

# Builds against the headers of the OBS version installed on this PC and an
# import library generated from its obs.dll (see build.ps1), so the full OBS
# source tree does not have to be compiled.
set(OBS_VERSION "33.0.2" CACHE STRING "OBS Studio version whose libobs headers are used")
set(LIBOBS_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/obs-studio-${OBS_VERSION}/libobs"
    CACHE PATH "libobs source folder (headers only)")
set(LIBOBS_IMPORT_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/obs-lib/obs.lib"
    CACHE FILEPATH "Import library generated from obs.dll")

if(NOT EXISTS "${LIBOBS_INCLUDE_DIR}/obs-module.h")
  message(FATAL_ERROR "libobs headers not found in ${LIBOBS_INCLUDE_DIR}. Run build.ps1.")
endif()
if(NOT EXISTS "${LIBOBS_IMPORT_LIB}")
  message(FATAL_ERROR "obs.lib not found at ${LIBOBS_IMPORT_LIB}. Run build.ps1.")
endif()

add_library(smooth-game-capture MODULE
  src/plugin-main.c
  src/smooth-capture.cpp
)

set_target_properties(smooth-game-capture PROPERTIES
  PREFIX ""
  C_STANDARD 17
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
)

target_include_directories(smooth-game-capture PRIVATE
  "${LIBOBS_INCLUDE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/obsconfig"
)

target_compile_definitions(smooth-game-capture PRIVATE
  UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS
  PLUGIN_VERSION="${PROJECT_VERSION}"
)

target_compile_options(smooth-game-capture PRIVATE
  /W3 /utf-8
  $<$<COMPILE_LANGUAGE:CXX>:/permissive- /EHsc /Zc:__cplusplus>
)

target_link_libraries(smooth-game-capture PRIVATE
  "${LIBOBS_IMPORT_LIB}"
  d3d11 dxgi dwmapi windowsapp
)

# Link optimized builds like a release: no incremental linking, and drop unused
# code and data (C++/WinRT headers otherwise leave about 1 MB in the dll).
string(REPLACE "/INCREMENTAL" "/INCREMENTAL:NO"
  CMAKE_MODULE_LINKER_FLAGS_RELWITHDEBINFO "${CMAKE_MODULE_LINKER_FLAGS_RELWITHDEBINFO}")
target_link_options(smooth-game-capture PRIVATE $<$<NOT:$<CONFIG:Debug>>:/OPT:REF /OPT:ICF>)

option(SGC_BUILD_TESTS "Build the headless end-to-end test" OFF)
if(SGC_BUILD_TESTS)
  add_executable(sgc-test-window tests/test-window.cpp)
  target_compile_definitions(sgc-test-window PRIVATE UNICODE _UNICODE NOMINMAX)
  target_link_libraries(sgc-test-window PRIVATE d3d11 dxgi ole32)

  add_executable(sgc-harness tests/harness.cpp tests/reference-capture.cpp)
  set_target_properties(sgc-harness PROPERTIES CXX_STANDARD 20)
  target_include_directories(sgc-harness PRIVATE
    "${LIBOBS_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/obsconfig")
  target_compile_definitions(sgc-harness PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_compile_options(sgc-harness PRIVATE /utf-8 /EHsc /permissive-)
  target_link_libraries(sgc-harness PRIVATE "${LIBOBS_IMPORT_LIB}" d3d11 dxgi dwmapi windowsapp pdh)
endif()
