cmake_minimum_required(VERSION 3.21)

project(
    SwiftGet
    VERSION 0.1.0
    DESCRIPTION "Cross-platform download manager"
    LANGUAGES C
)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(SG_BUILD_TESTS "Build tests" ON)
option(SG_BUILD_GUI "Build GTK application" ON)
option(SG_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)

find_package(PkgConfig REQUIRED)
find_package(CURL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET
    glib-2.0
    gio-2.0
)

add_library(sg_options INTERFACE)

if(MSVC)
    target_compile_options(sg_options INTERFACE /W4)
    if(SG_WARNINGS_AS_ERRORS)
        target_compile_options(sg_options INTERFACE /WX)
    endif()
else()
    target_compile_options(sg_options INTERFACE
        -Wall -Wextra -Wpedantic
    )
    if(SG_WARNINGS_AS_ERRORS)
        target_compile_options(sg_options INTERFACE -Werror)
    endif()
endif()

add_subdirectory(src)

if(SG_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()