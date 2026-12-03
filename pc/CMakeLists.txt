cmake_minimum_required(VERSION 3.22)
project(PicoIndexBridgePC LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # Match openhouse's static MSVC AVX2 triplet (x64-windows-static-avx2)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/W3 /utf-8 /bigobj /permissive- /Zc:__cplusplus /EHsc)
    if(VCPKG_TARGET_TRIPLET MATCHES "avx2")
        add_compile_options(/arch:AVX2)
    endif()
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

option(PIB_BUILD_WITH_OPENHOUSE "Embed openhouse liblh runtime in pib_daemon" ON)
set(PIB_OPENHOUSE_DIR "" CACHE PATH "Path to YusufOzmen01/openhouse checkout (defaults to third_party/openhouse submodule)")
if(NOT PIB_OPENHOUSE_DIR)
    if(DEFINED ENV{PIB_OPENHOUSE_DIR} AND NOT "$ENV{PIB_OPENHOUSE_DIR}" STREQUAL "")
        set(PIB_OPENHOUSE_DIR "$ENV{PIB_OPENHOUSE_DIR}")
    elseif(DEFINED ENV{OPENHOUSE_DIR} AND NOT "$ENV{OPENHOUSE_DIR}" STREQUAL "")
        set(PIB_OPENHOUSE_DIR "$ENV{OPENHOUSE_DIR}")
    else()
        set(PIB_OPENHOUSE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/openhouse")
    endif()
endif()

find_package(nlohmann_json REQUIRED)
option(PIB_BUILD_WITH_OPENVR "Enable read-only SteamVR OpenVR relay in pib_daemon" ON)
set(PIB_OPENVR_DIR "" CACHE PATH "Path to ValveSoftware/openvr SDK checkout")
if(NOT PIB_OPENVR_DIR)
    if(DEFINED ENV{PIB_OPENVR_DIR} AND NOT "$ENV{PIB_OPENVR_DIR}" STREQUAL "")
        set(PIB_OPENVR_DIR "$ENV{PIB_OPENVR_DIR}")
    elseif(DEFINED ENV{OPENVR_ROOT} AND NOT "$ENV{OPENVR_ROOT}" STREQUAL "")
        set(PIB_OPENVR_DIR "$ENV{OPENVR_ROOT}")
    endif()
endif()

if(PIB_BUILD_WITH_OPENHOUSE)
    if(NOT EXISTS "${PIB_OPENHOUSE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "OpenHouse (liblh) not found at '${PIB_OPENHOUSE_DIR}'. "
            "Run 'git submodule update --init third_party/openhouse', pass -DPIB_OPENHOUSE_DIR=<path>, "
            "or set -DPIB_BUILD_WITH_OPENHOUSE=OFF for a liblh-free test build.")
    endif()
    # Build ONLY liblh + its tracking/usb libraries (skip tests/viewer/tools/driver)
    set(LH_BUILD_USB ON CACHE BOOL "" FORCE)
    set(LH_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(LH_BUILD_VIEWER OFF CACHE BOOL "" FORCE)
    set(LH_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LH_BUILD_ORACLE_TESTS OFF CACHE BOOL "" FORCE)
    set(LH_BUILD_OPENVR_DRIVER OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PIB_OPENHOUSE_DIR}" "${CMAKE_BINARY_DIR}/openhouse")
    set(PIB_HAS_LIBLH ON)
else()
    set(PIB_HAS_LIBLH OFF)
endif()

add_library(pib_core STATIC
    src/config.cpp
    src/aligner.cpp
    src/ble_basestation.cpp
    src/power_manager.cpp
    src/process_monitor.cpp
    src/status_api.cpp
    src/udp_bridge.cpp
    src/openvr_relay.cpp
    src/steamvr_takeover.cpp
    src/lighthouse_host.cpp)
target_include_directories(pib_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../protocol)
target_link_libraries(pib_core PUBLIC
    nlohmann_json::nlohmann_json
    ws2_32
    iphlpapi
    advapi32
    windowsapp)
if(PIB_BUILD_WITH_OPENVR AND EXISTS "${PIB_OPENVR_DIR}/headers/openvr_capi.h")
    target_compile_definitions(pib_core PUBLIC PIB_WITH_OPENVR=1)
    target_include_directories(pib_core PRIVATE "${PIB_OPENVR_DIR}/headers")
endif()
if(PIB_HAS_LIBLH)
    target_compile_definitions(pib_core PUBLIC PIB_WITH_LIBLH=1)
    target_link_libraries(pib_core PUBLIC lh::lh)
endif()

add_executable(pib_daemon src/main.cpp)
target_link_libraries(pib_daemon PRIVATE pib_core winmm)
if(PIB_HAS_LIBLH AND WIN32)
    # Copy lh.dll alongside pib_daemon.exe so it launches cleanly out-of-the-box
    add_custom_command(TARGET pib_daemon POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:lh>
            $<TARGET_FILE_DIR:pib_daemon>
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PIB_OPENHOUSE_DIR}/LICENSE"
            "$<TARGET_FILE_DIR:pib_daemon>/OPENHOUSE-LICENSE.txt")
endif()

# Host unit + loopback integration test (also compiles headset/hook/src/virtual_state.cpp!)
add_executable(pib_tests
    tests/test_pib_pc.cpp
    ../headset/hook/src/focus_tracker.cpp
    ../headset/hook/src/virtual_state.cpp
    ../headset/hook/src/controller_shm.cpp)
target_include_directories(pib_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../headset/hook/src)
target_link_libraries(pib_tests PRIVATE pib_core)
if(PIB_BUILD_WITH_OPENVR AND EXISTS "${PIB_OPENVR_DIR}/headers/openvr_driver.h")
    add_library(pib_capture STATIC driver/input_capture.cpp driver/hand_preference.cpp)
    target_include_directories(pib_capture PUBLIC driver ../protocol "${PIB_OPENVR_DIR}/headers")
    target_compile_definitions(pib_tests PRIVATE PIB_TEST_OBSERVER=1)
    target_link_libraries(pib_tests PRIVATE pib_capture)
    add_library(driver_pib_observer SHARED driver/observer_driver.cpp)
    target_link_libraries(driver_pib_observer PRIVATE pib_capture)
    set(driver_root "${CMAKE_BINARY_DIR}/driver_pib_observer")
    set_target_properties(driver_pib_observer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "$<1:${driver_root}/bin/win64>")
    add_custom_command(TARGET driver_pib_observer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/driver/driver.vrdrivermanifest" "${driver_root}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PIB_OPENVR_DIR}/LICENSE" "${driver_root}/OPENVR-LICENSE.txt"
        VERBATIM)
endif()
if(PIB_HAS_LIBLH AND WIN32)
    add_custom_command(TARGET pib_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:lh>
            $<TARGET_FILE_DIR:pib_tests>)
endif()
