cmake_minimum_required(VERSION 3.27)
project(wivrn_pyrowave_windows LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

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
)
target_include_directories(pyrowave_hybrid_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${PYROWAVE_ROOT}"
    "${PYROWAVE_ROOT}/Granite/third_party/khronos/vulkan-headers/include"
)
target_compile_definitions(pyrowave_hybrid_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(pyrowave_hybrid_core PUBLIC
    "${PYROWAVE_LIB}"
    d3d11
    dxgi
    ws2_32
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

# 2. Live GPU Round-Trip Verification Test (PyroWave + 384x384 RAW Fovea)
add_executable(pyrowave_streamer_test
    src/streamer_test.cpp
)
target_link_libraries(pyrowave_streamer_test PRIVATE pyrowave_hybrid_core)

# 3. Native SteamVR Dashboard Settings Overlay (live PyroWave / RAW Fovea / IPD / FOV menu)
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
)
