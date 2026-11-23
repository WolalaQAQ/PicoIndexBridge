cmake_minimum_required(VERSION 3.22)
project(pib_settings C CXX ASM)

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
    PICOET_SHADOWHOOK_NO_ELF_GAP
    SH_CONFIG_TRY_HOOK_WITHOUT_ISLAND
    SH_CONFIG_TRY_WITH_EXIT=1
    SH_CONFIG_DETECT_HOOK_LOOP=0)
target_compile_options(shadowhook_obj PRIVATE -O2 -fPIC -Wno-unused-parameter)

# Order ShadowHook objects before our sources so sh_errno_ctor runs first in .init_array.
add_library(pib_settings SHARED
    $<TARGET_OBJECTS:shadowhook_obj>
    src/settings_hook.cpp)

target_include_directories(pib_settings PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../common
    ${CMAKE_CURRENT_SOURCE_DIR}/../../protocol
    ${SH_DIR}/include
    ${SH_DIR}/third_party/xdl)

target_compile_features(pib_settings PRIVATE cxx_std_17)
target_compile_options(pib_settings PRIVATE -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(pib_settings PRIVATE log dl)
target_link_options(pib_settings PRIVATE -Wl,--gc-sections)
