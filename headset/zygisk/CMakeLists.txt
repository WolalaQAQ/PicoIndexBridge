cmake_minimum_required(VERSION 3.22)
project(pib_zygisk LANGUAGES CXX)

add_library(pib_zygisk SHARED src/module.cpp)
set_target_properties(pib_zygisk PROPERTIES
    OUTPUT_NAME "arm64-v8a"
    PREFIX "")
target_compile_options(pib_zygisk PRIVATE
    -O2 -fPIC -Wall -Wextra -Wno-unused-parameter
    -fno-exceptions -fno-rtti -fno-threadsafe-statics)
target_link_options(pib_zygisk PRIVATE "-s")
target_link_libraries(pib_zygisk PRIVATE log dl)
