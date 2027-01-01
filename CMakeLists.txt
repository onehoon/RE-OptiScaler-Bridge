cmake_minimum_required(VERSION 3.20)
project(RE4_FSR2_OptiScaler_Bridge LANGUAGES CXX)
enable_language(RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT MSVC)
    message(FATAL_ERROR "This project targets Windows x64 with MSVC.")
endif()

include(FetchContent)

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

# ---------------------------------------------------------------------------
# Microsoft Detours (fetched automatically by CMake, MIT License)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    detours_src
    GIT_REPOSITORY https://github.com/microsoft/Detours.git
    GIT_TAG        8ec477064c39a260fb6d9916c3e602168e63c0a4
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(detours_src)

configure_file(src/universal/licenses.rc.in ${CMAKE_CURRENT_BINARY_DIR}/licenses.rc @ONLY)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" bridge_license)
file(READ "${detours_src_SOURCE_DIR}/LICENSE.md" detours_license)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/universal-license-notices.txt"
    "REUpscalerBridge\n${bridge_license}\nMicrosoft Detours\n${detours_license}")

add_library(detours STATIC
    ${detours_src_SOURCE_DIR}/src/detours.cpp
    ${detours_src_SOURCE_DIR}/src/modules.cpp
    ${detours_src_SOURCE_DIR}/src/disasm.cpp
    ${detours_src_SOURCE_DIR}/src/image.cpp
    ${detours_src_SOURCE_DIR}/src/creatwth.cpp
    ${detours_src_SOURCE_DIR}/src/disolx64.cpp
)
target_include_directories(detours PUBLIC ${detours_src_SOURCE_DIR}/src)
target_compile_definitions(detours PRIVATE _AMD64_)
target_compile_options(detours PRIVATE /W0)

# ---------------------------------------------------------------------------
# 1. ffx_fsr2_api_x64.dll — FSR 2.1.2 C ABI shim hooked by unmodified OptiScaler
# ---------------------------------------------------------------------------
add_library(ffx_fsr2_api_x64 SHARED
    src/ffx_fsr2_api_x64/ffx_fsr2_api_x64.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/licenses.rc
)
target_include_directories(ffx_fsr2_api_x64 PRIVATE include)
# CRITICAL: disable ICF so all 5 exported stubs keep unique addresses and >=16B
# bodies for Detours hooks installed by standard OptiScaler.
target_link_options(ffx_fsr2_api_x64 PRIVATE /OPT:NOICF)
set_target_properties(ffx_fsr2_api_x64 PROPERTIES
    OUTPUT_NAME "ffx_fsr2_api_x64"
)

# ---------------------------------------------------------------------------
# 2. re4_fsr2_bridge.dll — Core RE4 FSR 2 bridge + REFramework C++ plugin
# ---------------------------------------------------------------------------
add_library(re4_fsr2_bridge SHARED
    src/bridge/log.cpp
    src/bridge/re4_engine.cpp
    src/bridge/fsr2_client.cpp
    src/bridge/d3d12_bridge.cpp
    src/bridge/dllmain.cpp
)
target_include_directories(re4_fsr2_bridge PRIVATE include src/bridge)
target_link_libraries(re4_fsr2_bridge PRIVATE detours d3d12 dxgi)
target_compile_options(re4_fsr2_bridge PRIVATE /W4 /EHa)
set_target_properties(re4_fsr2_bridge PROPERTIES
    OUTPUT_NAME "re4_fsr2_bridge"
)

# ---------------------------------------------------------------------------
# 2b. re2_fsr2_bridge.dll — RE2 Remake bridge (shared RE Engine DX12 core)
# ---------------------------------------------------------------------------
add_library(re2_fsr2_bridge SHARED
    src/bridge/log.cpp
    src/bridge/re4_engine.cpp
    src/bridge/mv_convert.cpp
    src/bridge/mip_bias.cpp
    src/bridge/re_dx12_engine.cpp
    src/bridge/fsr2_client.cpp
    src/bridge/d3d12_bridge.cpp
    src/bridge/re_dx12_dllmain.cpp
)
target_include_directories(re2_fsr2_bridge PRIVATE include src/bridge)
target_compile_definitions(re2_fsr2_bridge PRIVATE RE_BRIDGE_GAME_RE2)
target_link_libraries(re2_fsr2_bridge PRIVATE detours d3d12 dxgi)
target_compile_options(re2_fsr2_bridge PRIVATE /W4 /EHa)
set_target_properties(re2_fsr2_bridge PROPERTIES
    OUTPUT_NAME "re2_fsr2_bridge"
)

# ---------------------------------------------------------------------------
# 2c. re3_fsr2_bridge.dll — RE3 Remake bridge (shared RE Engine DX12 core)
# ---------------------------------------------------------------------------
add_library(re3_fsr2_bridge SHARED
    src/bridge/log.cpp
    src/bridge/re4_engine.cpp
    src/bridge/mv_convert.cpp
    src/bridge/mip_bias.cpp
    src/bridge/re_dx12_engine.cpp
    src/bridge/fsr2_client.cpp
    src/bridge/d3d12_bridge.cpp
    src/bridge/re_dx12_dllmain.cpp
)
target_include_directories(re3_fsr2_bridge PRIVATE include src/bridge)
target_compile_definitions(re3_fsr2_bridge PRIVATE RE_BRIDGE_GAME_RE3)
target_link_libraries(re3_fsr2_bridge PRIVATE detours d3d12 dxgi)
target_compile_options(re3_fsr2_bridge PRIVATE /W4 /EHa)
set_target_properties(re3_fsr2_bridge PROPERTIES
    OUTPUT_NAME "re3_fsr2_bridge"
)

# ---------------------------------------------------------------------------
# 2d. re7_fsr2_bridge.dll — RE7 Biohazard DX12 bridge (shared RE Engine DX12 core)
# ---------------------------------------------------------------------------
add_library(re7_fsr2_bridge SHARED
    src/bridge/log.cpp
    src/bridge/re4_engine.cpp
    src/bridge/mv_convert.cpp
    src/bridge/mip_bias.cpp
    src/bridge/re_dx12_engine.cpp
    src/bridge/fsr2_client.cpp
    src/bridge/d3d12_bridge.cpp
    src/bridge/re_dx12_dllmain.cpp
)
target_include_directories(re7_fsr2_bridge PRIVATE include src/bridge)
target_compile_definitions(re7_fsr2_bridge PRIVATE RE_BRIDGE_GAME_RE7)
target_link_libraries(re7_fsr2_bridge PRIVATE detours d3d12 dxgi)
target_compile_options(re7_fsr2_bridge PRIVATE /W4 /EHa)
set_target_properties(re7_fsr2_bridge PROPERTIES
    OUTPUT_NAME "re7_fsr2_bridge"
)

# ---------------------------------------------------------------------------
# 2d. re8_fsr2_bridge.dll — Resident Evil Village (RE8) bridge
# ---------------------------------------------------------------------------
add_library(re8_fsr2_bridge SHARED
    src/bridge/log.cpp
    src/bridge/mv_convert.cpp
    src/bridge/mip_bias.cpp
    src/bridge/re8_engine.cpp
    src/bridge/fsr2_client.cpp
    src/bridge/re8_dllmain.cpp
)
target_include_directories(re8_fsr2_bridge PRIVATE include src/bridge)
target_link_libraries(re8_fsr2_bridge PRIVATE detours d3d12 dxgi)
target_compile_options(re8_fsr2_bridge PRIVATE /W4 /EHa)
set_target_properties(re8_fsr2_bridge PROPERTIES
    OUTPUT_NAME "re8_fsr2_bridge"
)

# ---------------------------------------------------------------------------
# 2f. dmc5_fsr2_bridge.dll — Devil May Cry 5 (DX12) bridge
# ---------------------------------------------------------------------------
add_library(dmc5_fsr2_bridge SHARED
    src/bridge/log.cpp
    src/bridge/mv_convert.cpp
    src/bridge/mip_bias.cpp
    src/bridge/dmc5_engine.cpp
    src/bridge/fsr2_client.cpp
    src/bridge/dmc5_dllmain.cpp
)
target_include_directories(dmc5_fsr2_bridge PRIVATE include src/bridge)
target_link_libraries(dmc5_fsr2_bridge PRIVATE detours d3d12 dxgi)
target_compile_options(dmc5_fsr2_bridge PRIVATE /W4 /EHa)
set_target_properties(dmc5_fsr2_bridge PROPERTIES
    OUTPUT_NAME "dmc5_fsr2_bridge"
)

# ---------------------------------------------------------------------------
# 3. version.dll — Optional standalone loader (when REFramework is not used)
# ---------------------------------------------------------------------------
add_library(version_loader SHARED
    src/loader_version/version_proxy.cpp
    src/loader_version/version.def
)
target_compile_options(version_loader PRIVATE /W4)
set_target_properties(version_loader PROPERTIES
    OUTPUT_NAME "version"
)

# ---------------------------------------------------------------------------
# 4. Unit tests (ABI layout and shim export verification)
# ---------------------------------------------------------------------------
enable_testing()
add_executable(bridge_tests
    tests/bridge_tests.cpp
)
target_include_directories(bridge_tests PRIVATE include src/bridge)
target_link_libraries(bridge_tests PRIVATE d3d12)
target_compile_options(bridge_tests PRIVATE /W4)
add_test(NAME bridge_tests COMMAND bridge_tests $<TARGET_FILE:ffx_fsr2_api_x64>)

# Universal OptiScaler ASI. Legacy targets remain available for backports.
add_library(REUpscalerBridge SHARED
    src/universal/UniversalEntry.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/licenses.rc
    src/bridge/log.cpp src/bridge/re4_engine.cpp src/bridge/re_dx12_engine.cpp
    src/bridge/re8_engine.cpp src/bridge/dmc5_engine.cpp src/bridge/mv_convert.cpp
    src/bridge/mip_bias.cpp src/bridge/fsr2_client.cpp src/bridge/d3d12_bridge.cpp
)
target_include_directories(REUpscalerBridge PRIVATE include src/bridge src/universal)
target_compile_definitions(REUpscalerBridge PRIVATE RE_BRIDGE_UNIVERSAL)
target_compile_options(REUpscalerBridge PRIVATE /W4 /EHa)
target_link_libraries(REUpscalerBridge PRIVATE detours d3d12 dxgi)
set_target_properties(REUpscalerBridge PROPERTIES SUFFIX ".asi")
add_executable(router_tests tests/router_tests.cpp)
target_include_directories(router_tests PRIVATE src/universal)
add_test(NAME router_tests COMMAND router_tests)

add_executable(re8_binding_gpu_tests
    tests/re8_binding_gpu_tests.cpp src/bridge/mv_convert.cpp src/bridge/log.cpp)
target_include_directories(re8_binding_gpu_tests PRIVATE src/bridge)
target_link_libraries(re8_binding_gpu_tests PRIVATE d3d12 dxgi d3dcompiler)
target_compile_options(re8_binding_gpu_tests PRIVATE /W4)
add_test(NAME re8_binding_gpu_tests COMMAND re8_binding_gpu_tests)
set_tests_properties(re8_binding_gpu_tests PROPERTIES SKIP_RETURN_CODE 77)
