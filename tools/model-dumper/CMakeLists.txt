cmake_minimum_required(VERSION 3.16)
project(dk2_model_dumper C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(PNG REQUIRED libpng)

add_executable(model-dumper
    src/main.c
    src/bf_tex.c
)

target_include_directories(model-dumper PRIVATE
    src
    ${PNG_INCLUDE_DIRS}
)

target_link_libraries(model-dumper PRIVATE
    ${PNG_LIBRARIES}
    m
)

target_compile_options(model-dumper PRIVATE -O2 -Wall -Wextra)
