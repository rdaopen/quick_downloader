cmake_minimum_required(VERSION 3.24)

project(
    SwiftGet
    VERSION 0.1.0
    DESCRIPTION "Cross-platform download manager"
    LANGUAGES C
)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(SG_BUILD_GUI "Build GTK4 desktop application" ON)
option(SG_BUILD_CLI "Build command-line downloader" ON)
option(SG_POLLING_NETWORK "Use the active-only Multi polling driver (always on Windows)" OFF)
option(SG_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

find_package(PkgConfig REQUIRED)
find_package(SQLite3 REQUIRED)

pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET
    glib-2.0>=2.66
    gio-2.0>=2.66
)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl>=7.68)

if(SG_BUILD_GUI)
    pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
endif()

add_library(sg_warnings INTERFACE)

if(MSVC)
    target_compile_options(sg_warnings INTERFACE /W4)
    if(SG_WARNINGS_AS_ERRORS)
        target_compile_options(sg_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(sg_warnings INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes
    )
    if(SG_WARNINGS_AS_ERRORS)
        target_compile_options(sg_warnings INTERFACE -Werror)
    endif()
endif()

add_library(swiftget_core STATIC
    src/core/sg_core.c
    src/core/sg_database.c
    src/core/sg_repository.c
    src/core/sg_history.c
    src/platform/sg_platform_file.c
    src/network/sg_network.c
    src/download/sg_download_job.c
    src/download/sg_manager.c
    src/download/sg_recovery.c
    src/download/sg_segment_plan.c
    src/download/sg_segment_job.c
)

set_target_properties(swiftget_core PROPERTIES OUTPUT_NAME swiftget)
if(SG_POLLING_NETWORK)
    target_compile_definitions(swiftget_core PRIVATE SG_POLLING_NETWORK=1)
endif()
if(WIN32)
    target_compile_definitions(swiftget_core PRIVATE _WIN32_WINNT=0x0A00)
else()
    target_compile_definitions(swiftget_core PRIVATE _FILE_OFFSET_BITS=64)
endif()
target_include_directories(swiftget_core PUBLIC
    ${PROJECT_SOURCE_DIR}/include
)

target_link_libraries(swiftget_core
    PUBLIC PkgConfig::GLIB
    PRIVATE PkgConfig::CURL SQLite::SQLite3 sg_warnings
)

if(SG_BUILD_GUI)
    add_executable(swiftget
        src/ui/main.c
        src/ui/sg_application.c
        src/ui/sg_dashboard.c
        src/ui/sg_row.c
        src/ui/sg_notification.c
    )
    target_link_libraries(swiftget PRIVATE
        swiftget_core PkgConfig::GTK4 sg_warnings
    )
endif()

if(SG_BUILD_CLI)
    add_executable(swiftget-cli src/cli/main.c)
    target_link_libraries(swiftget-cli PRIVATE swiftget_core sg_warnings)
endif()

include(GNUInstallDirs)
if(SG_BUILD_GUI)
    install(TARGETS swiftget RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        install(FILES packaging/linux/org.swiftget.SwiftGet.desktop
                DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    endif()
endif()
if(SG_BUILD_CLI)
    install(TARGETS swiftget-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

include(CTest)

if(BUILD_TESTING)
    add_executable(test_core tests/test_core.c)
    target_link_libraries(test_core PRIVATE swiftget_core sg_warnings)
    add_test(NAME core_tests COMMAND test_core)

    add_executable(test_database tests/test_database.c)
    target_link_libraries(test_database PRIVATE swiftget_core sg_warnings)
    add_test(NAME database_tests COMMAND test_database)

    add_executable(test_platform_file tests/test_platform_file.c)
    target_link_libraries(test_platform_file PRIVATE swiftget_core sg_warnings)
    add_test(NAME platform_file_tests COMMAND test_platform_file)

    add_executable(test_history tests/test_history.c)
    target_link_libraries(test_history PRIVATE swiftget_core SQLite::SQLite3 sg_warnings)
    add_test(NAME history_tests COMMAND test_history)

    # This model has no GTK/display dependency, so test it even in CLI builds.
    add_executable(test_ui_model tests/test_ui_model.c src/ui/sg_row.c)
    target_include_directories(test_ui_model PRIVATE ${PROJECT_SOURCE_DIR}/src/ui)
    target_link_libraries(test_ui_model PRIVATE swiftget_core sg_warnings)
    add_test(NAME ui_model_tests COMMAND test_ui_model)

    # Python is only required to run the local integration fixture.
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_executable(test_network tests/test_network.c)
    target_link_libraries(test_network PRIVATE swiftget_core sg_warnings)
    add_test(NAME network_tests
        COMMAND
            ${Python3_EXECUTABLE}
            "${PROJECT_SOURCE_DIR}/tests/fixtures/http_server/run_network_tests.py"
            $<TARGET_FILE:test_network>
    )
    set_tests_properties(network_tests PROPERTIES TIMEOUT 100)

    add_executable(test_download tests/test_download.c)
    target_link_libraries(test_download PRIVATE swiftget_core sg_warnings)
    add_test(NAME download_tests
        COMMAND
            ${Python3_EXECUTABLE}
            "${PROJECT_SOURCE_DIR}/tests/fixtures/http_server/run_network_tests.py"
            $<TARGET_FILE:test_download>
    )
    set_tests_properties(download_tests PROPERTIES TIMEOUT 100)

    add_executable(test_manager tests/test_manager.c)
    target_link_libraries(test_manager PRIVATE swiftget_core SQLite::SQLite3 sg_warnings)
    add_test(NAME manager_tests
        COMMAND
            ${Python3_EXECUTABLE}
            "${PROJECT_SOURCE_DIR}/tests/fixtures/http_server/run_network_tests.py"
            $<TARGET_FILE:test_manager>
    )
    set_tests_properties(manager_tests PROPERTIES TIMEOUT 100)

    if(UNIX OR WIN32)
        add_executable(test_recovery tests/test_recovery.c)
        target_link_libraries(test_recovery PRIVATE swiftget_core SQLite::SQLite3 sg_warnings)
        add_test(NAME recovery_tests
            COMMAND
                ${Python3_EXECUTABLE}
                "${PROJECT_SOURCE_DIR}/tests/fixtures/http_server/run_network_tests.py"
                $<TARGET_FILE:test_recovery>
        )
        set_tests_properties(recovery_tests PROPERTIES TIMEOUT 100)

        add_executable(test_segmented tests/test_segmented.c)
        target_link_libraries(test_segmented PRIVATE swiftget_core SQLite::SQLite3 sg_warnings)
        add_test(NAME segmented_tests
            COMMAND
                ${Python3_EXECUTABLE}
                "${PROJECT_SOURCE_DIR}/tests/fixtures/http_server/run_network_tests.py"
                $<TARGET_FILE:test_segmented>
        )
        set_tests_properties(segmented_tests PROPERTIES TIMEOUT 120)

        if(SG_BUILD_CLI)
            add_test(NAME segmented_crash_tests
                COMMAND
                    ${Python3_EXECUTABLE}
                    "${PROJECT_SOURCE_DIR}/tests/test_segment_crash.py"
                    $<TARGET_FILE:swiftget-cli>
            )
            set_tests_properties(segmented_crash_tests PROPERTIES TIMEOUT 100)
            add_test(NAME recovery_crash_tests
                COMMAND
                    ${Python3_EXECUTABLE}
                    "${PROJECT_SOURCE_DIR}/tests/test_recovery_crash.py"
                    $<TARGET_FILE:swiftget-cli>
            )
            set_tests_properties(recovery_crash_tests PROPERTIES TIMEOUT 120)
        endif()
    endif()

endif()
