cmake_minimum_required(VERSION 3.24)

project(
    SwiftGet
    VERSION 0.1.0
    DESCRIPTION "File and media download manager"
    LANGUAGES C
)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Dependencies
find_package(PkgConfig REQUIRED)
find_package(SQLite3 REQUIRED)

pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET
    glib-2.0 gio-2.0
)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)

# Compiler warnings
add_library(sg_warnings INTERFACE)

if(MSVC)
    target_compile_options(sg_warnings INTERFACE /W4)
else()
    target_compile_options(sg_warnings INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Wstrict-prototypes
    )
endif()

# Core library
add_library(swiftget_core STATIC
    src/core/sg_core.c
)

set_target_properties(swiftget_core PROPERTIES
    OUTPUT_NAME swiftget
)

target_include_directories(swiftget_core PUBLIC
    ${PROJECT_SOURCE_DIR}/include
)

target_link_libraries(swiftget_core
    PUBLIC PkgConfig::GLIB
    PRIVATE
        PkgConfig::CURL
        SQLite::SQLite3
        sg_warnings
)

# GTK4 application
add_executable(swiftget
    src/ui/main.c
    src/ui/sg_application.c
)

target_link_libraries(swiftget PRIVATE
    swiftget_core
    PkgConfig::GTK4
    sg_warnings
)

# Testing
include(CTest)

if(BUILD_TESTING)
    add_executable(test_core
        tests/test_core.c
    )

    target_link_libraries(test_core PRIVATE
        swiftget_core
        sg_warnings
    )

    add_test(NAME core_tests COMMAND test_core)
endif()
