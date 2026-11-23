cmake_minimum_required(VERSION 3.22)
project(pib_vrshell C CXX ASM)

set(SH_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/shadowhook-2.0.1/cpp)
file(GLOB SH_SRC
    ${SH_DIR}/*.c
    ${SH_DIR}/arch/arm64/*.c
    ${SH_DIR}/arch/arm64/*.S
    ${SH_DIR}/common/*.c
    ${SH_DIR}/third_party/*/*.c)
list(FILTER SH_SRC EXCLUDE REGEX ".*/sh_jni\\.c$")

add_library(shadowhook_obj OBJECT ${SH_SRC})
target_include_directories(shadowhook_obj PRIVATE
    ${SH_DIR}/include ${SH_DIR} ${SH_DIR}/arch/arm64 ${SH_DIR}/common
    ${SH_DIR}/third_party/bsd ${SH_DIR}/third_party/lss ${SH_DIR}/third_party/xdl)
target_compile_definitions(shadowhook_obj PRIVATE
    PICOET_SHADOWHOOK_NO_LINKER_MONITOR
    PICOET_SHADOWHOOK_NO_ELF_GAP
    SH_CONFIG_TRY_HOOK_WITHOUT_ISLAND
    SH_CONFIG_TRY_WITH_EXIT=1
    SH_CONFIG_DETECT_HOOK_LOOP=0)
target_compile_options(shadowhook_obj PRIVATE -O2 -fPIC -Wno-unused-parameter)

add_library(pib_vrshell SHARED $<TARGET_OBJECTS:shadowhook_obj> src/vrshell_hook.cpp
    ../hook/src/controller_shm.cpp)
target_include_directories(pib_vrshell PRIVATE ../common ../common/include ${SH_DIR}/include ${SH_DIR}/third_party/xdl)
target_compile_features(pib_vrshell PRIVATE cxx_std_17)
target_compile_options(pib_vrshell PRIVATE -O2 -fvisibility=hidden -Wall -Wextra)
target_link_libraries(pib_vrshell PRIVATE log dl)
target_link_options(pib_vrshell PRIVATE -Wl,--gc-sections
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
set_property(TARGET pib_vrshell APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
