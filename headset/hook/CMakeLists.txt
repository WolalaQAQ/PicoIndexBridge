cmake_minimum_required(VERSION 3.22)
project(pib_hook C CXX ASM)

set(SH_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/shadowhook")
if(NOT EXISTS "${SH_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "ShadowHook submodule not found at '${SH_ROOT}'. "
        "Run 'git submodule update --init headset/third_party/shadowhook'.")
endif()
set(SHADOWHOOK_STATIC_NO_LINKER_MONITOR ON CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_NO_ELF_GAP OFF CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_TRY_HOOK_WITHOUT_ISLAND OFF CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_TRY_WITH_EXIT ON CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_DETECT_HOOK_LOOP OFF CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_HIDDEN_VISIBILITY OFF CACHE BOOL "" FORCE)
set(SHADOWHOOK_STATIC_OPT_FLAG "-O2" CACHE STRING "" FORCE)
add_subdirectory("${SH_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/shadowhook" EXCLUDE_FROM_ALL)

# Order ShadowHook objects before our sources so sh_errno_ctor runs first in .init_array.
add_library(pib_hook SHARED
    $<TARGET_OBJECTS:shadowhook_obj>
    src/virtual_state.cpp
    src/controller_shm.cpp
    src/focus_tracker.cpp
    src/hook_main.cpp)
set_target_properties(pib_hook PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON)
target_include_directories(pib_hook PRIVATE
    $<TARGET_PROPERTY:shadowhook::obj,INTERFACE_INCLUDE_DIRECTORIES>
    ${CMAKE_CURRENT_SOURCE_DIR}/../common/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../protocol
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(pib_hook PRIVATE
    -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti)
target_link_options(pib_hook PRIVATE "-s")
target_link_libraries(pib_hook PRIVATE shadowhook::xdl_headers log dl)
