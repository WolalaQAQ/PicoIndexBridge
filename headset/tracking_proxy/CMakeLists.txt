cmake_minimum_required(VERSION 3.22)
project(pib_tracking_proxy LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

add_library(pib_tracking_encoder STATIC ../hook/src/controller_shm.cpp)
set_target_properties(pib_tracking_encoder PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(pib_tracking_encoder PUBLIC ../hook/src ../common/include)

if(NOT ANDROID OR NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "Build the Phase 1 probe for Android arm64-v8a (API 29 or newer)")
endif()

# Link-only stand-in and a harmless loader fixture. Never package it as an OEM DSO.
add_library(pvrtrackingservice_orig SHARED tests/link_fixture.cpp tests/link_fixture_calls.cpp)
add_library(pib_tracking_proxy SHARED src/tracking_proxy.cpp)
option(PIB_TRACKING_ISOLATED_TEST "Enable the isolated loader and publisher probe" OFF)
if(PIB_TRACKING_ISOLATED_TEST)
    target_compile_definitions(pib_tracking_proxy PRIVATE PIB_TRACKING_ISOLATED_TEST)
endif()
target_link_options(pib_tracking_proxy PRIVATE
    "LINKER:--no-as-needed" "LINKER:-z,now" "LINKER:--exclude-libs,ALL")
target_link_libraries(pib_tracking_proxy PRIVATE pvrtrackingservice_orig pib_tracking_encoder dl log)
target_compile_options(pib_tracking_proxy PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)

add_executable(pib_tracking_probe tests/tracking_probe.cpp)
target_link_libraries(pib_tracking_probe PRIVATE pib_tracking_encoder dl)
target_compile_options(pib_tracking_probe PRIVATE -Wall -Wextra)
target_include_directories(pib_tracking_probe PRIVATE src)
target_include_directories(pvrtrackingservice_orig PRIVATE src)
