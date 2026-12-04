cmake_minimum_required(VERSION 3.22)
project(pib_xrshell C CXX ASM)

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
set(SHADOWHOOK_STATIC_HIDDEN_VISIBILITY ON CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_OPT_FLAG "-O2" CACHE STRING "" FORCE)
add_subdirectory("${SH_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/shadowhook" EXCLUDE_FROM_ALL)

# Order ShadowHook objects before our sources so sh_errno_ctor runs first in .init_array.
add_library(pib_xrshell SHARED
    $<TARGET_OBJECTS:shadowhook_obj>
    src/xrshell_hook.cpp)

target_include_directories(pib_xrshell PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../common
    ${CMAKE_CURRENT_SOURCE_DIR}/../common/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../protocol
    $<TARGET_PROPERTY:shadowhook::obj,INTERFACE_INCLUDE_DIRECTORIES>)

target_compile_features(pib_xrshell PRIVATE cxx_std_17)
target_compile_options(pib_xrshell PRIVATE -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(pib_xrshell PRIVATE shadowhook::xdl_headers log dl)
target_link_options(pib_xrshell PRIVATE -Wl,--gc-sections)
