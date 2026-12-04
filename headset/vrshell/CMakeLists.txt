cmake_minimum_required(VERSION 3.22)
project(pib_vrshell C CXX ASM)

set(SH_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/shadowhook")
if(NOT EXISTS "${SH_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "ShadowHook submodule not found at '${SH_ROOT}'. "
        "Run 'git submodule update --init headset/third_party/shadowhook'.")
endif()
set(SHADOWHOOK_STATIC_NO_LINKER_MONITOR ON CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_NO_ELF_GAP ON CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_TRY_HOOK_WITHOUT_ISLAND ON CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_TRY_WITH_EXIT ON CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_DETECT_HOOK_LOOP OFF CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_HIDDEN_VISIBILITY OFF CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_OPT_FLAG "-O2" CACHE STRING "" FORCE)
add_subdirectory("${SH_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/shadowhook" EXCLUDE_FROM_ALL)

add_library(pib_vrshell SHARED $<TARGET_OBJECTS:shadowhook_obj> src/vrshell_hook.cpp)
target_include_directories(pib_vrshell PRIVATE
    ../common
    ../common/include
    $<TARGET_PROPERTY:shadowhook::obj,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_features(pib_vrshell PRIVATE cxx_std_17)
target_compile_options(pib_vrshell PRIVATE -O2 -fvisibility=hidden -Wall -Wextra)
target_link_libraries(pib_vrshell PRIVATE shadowhook::xdl_headers log dl)
target_link_options(pib_vrshell PRIVATE -Wl,--gc-sections
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
set_property(TARGET pib_vrshell APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
