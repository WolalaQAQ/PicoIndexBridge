cmake_minimum_required(VERSION 3.22)
project(pib_companion LANGUAGES C)

add_executable(pib_companion src/companion.c)
target_compile_options(pib_companion PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_options(pib_companion PRIVATE "-s")
target_link_libraries(pib_companion PRIVATE log)
