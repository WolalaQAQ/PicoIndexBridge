cmake_minimum_required(VERSION 3.22)
project(pib_hook C CXX ASM)

set(SH_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/shadowhook-2.0.1/cpp)
file(GLOB SH_SRC
    ${SH_DIR}/*.c
    ${SH_DIR}/arch/arm64/*.c
    ${SH_DIR}/arch/arm64/*.S
    ${SH_DIR}/common/*.c
    ${SH_DIR}/third_party/*/*.c)
list(FILTER SH_SRC EXCLUDE REGEX ".*/sh_jni\\.c$")

add_library(shadowhook_obj OBJECT ${SH_SRC})
target_include_directories(shadowhook_obj PUBLIC
    ${SH_DIR}/include
    ${SH_DIR}
    ${SH_DIR}/arch/arm64
    ${SH_DIR}/common
    ${SH_DIR}/third_party/bsd
    ${SH_DIR}/third_party/lss
    ${SH_DIR}/third_party/xdl)
target_compile_definitions(shadowhook_obj PRIVATE
    PICOET_SHADOWHOOK_NO_LINKER_MONITOR
    SH_CONFIG_TRY_WITH_EXIT=1
    SH_CONFIG_DETECT_HOOK_LOOP=0)
target_compile_options(shadowhook_obj PRIVATE -O2 -fPIC -Wno-unused-parameter)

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
    ${SH_DIR}/include
    ${SH_DIR}/third_party/xdl
    ${CMAKE_CURRENT_SOURCE_DIR}/../common/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../protocol
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(pib_hook PRIVATE
    -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti)
target_link_options(pib_hook PRIVATE "-s")
target_link_libraries(pib_hook PRIVATE log dl)
