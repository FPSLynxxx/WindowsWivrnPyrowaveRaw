cmake_minimum_required(VERSION 3.27)
project(wivrn_pyrowave_windows LANGUAGES CXX)

include(FetchContent)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Header-only dependencies for exact WiVRn wire protocol & protocol_version parity
FetchContent_Declare(
    magic_enum
    GIT_REPOSITORY https://github.com/Neargye/magic_enum.git
    GIT_TAG v0.9.7
    GIT_SHALLOW TRUE
)
FetchContent_Declare(
    boost_pfr
    GIT_REPOSITORY https://github.com/boostorg/pfr.git
    GIT_TAG 2.2.0
    GIT_SHALLOW TRUE
)
FetchContent_Declare(
    openxr_sdk
    GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
    GIT_TAG release-1.1.43
    GIT_SHALLOW TRUE
)
FetchContent_Populate(magic_enum)
FetchContent_Populate(boost_pfr)
FetchContent_Populate(openxr_sdk)

set(PYROWAVE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../external/pyrowave-vr")
set(PYROWAVE_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build-pyrowave")

set(PYROWAVE_LIB "${PYROWAVE_BUILD_DIR}/pyrowave-shared.lib")
if (NOT EXISTS "${PYROWAVE_LIB}")
    message(FATAL_ERROR "Build pyrowave-shared in ${PYROWAVE_BUILD_DIR} first.")
endif()

add_library(pyrowave_hybrid_core STATIC
    src/config.h
    src/pyrowave_hybrid_encoder.h
    src/pyrowave_hybrid_encoder.cpp
    src/net_transport.h
    src/net_transport.cpp
    src/mdns_advertiser.h
    src/mdns_advertiser.cpp
    src/wivrn_protocol.h
    src/wivrn_protocol.cpp
)
target_include_directories(pyrowave_hybrid_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wivrn_compat"
    "${CMAKE_CURRENT_SOURCE_DIR}/../common"
    "${magic_enum_SOURCE_DIR}/include"
    "${magic_enum_SOURCE_DIR}/include/magic_enum"
    "${boost_pfr_SOURCE_DIR}/include"
    "${openxr_sdk_SOURCE_DIR}/include"
    "${PYROWAVE_ROOT}"
    "${PYROWAVE_ROOT}/Granite/third_party/khronos/vulkan-headers/include"
)
target_compile_definitions(pyrowave_hybrid_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_link_libraries(pyrowave_hybrid_core PUBLIC
    "${PYROWAVE_LIB}"
    d3d11
    dxgi
    ws2_32
    iphlpapi
)

# 1. Native Windows SteamVR Driver DLL
add_library(driver_wivrn_pyrowave SHARED
    src/driver_main.cpp
)
target_include_directories(driver_wivrn_pyrowave PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
target_link_libraries(driver_wivrn_pyrowave PRIVATE pyrowave_hybrid_core)
set_target_properties(driver_wivrn_pyrowave PROPERTIES
    PREFIX ""
    OUTPUT_NAME "driver_wivrn_pyrowave"
)

# 2. Live GPU Round-Trip Verification Test (PyroWave + RAW Fovea)
add_executable(pyrowave_streamer_test
    src/streamer_test.cpp
)
target_link_libraries(pyrowave_streamer_test PRIVATE pyrowave_hybrid_core)

# 3. Native SteamVR Dashboard Settings Overlay + Desktop GUI + Perf HUD
add_executable(wivrn_pyrowave_settings WIN32
    src/settings_overlay.cpp
)
target_include_directories(wivrn_pyrowave_settings PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
target_compile_definitions(wivrn_pyrowave_settings PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(wivrn_pyrowave_settings PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openvr_api.lib"
    d3d11
    gdi32
    user32
    shell32
)
