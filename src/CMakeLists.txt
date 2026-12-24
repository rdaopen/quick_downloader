add_library(swiftget_core STATIC
    common/sg_types.c
    common/sg_error.c
    common/sg_logging.c

    core/sg_application.c
    core/sg_events.c
    core/sg_config.c
    core/sg_lifecycle.c

    network/sg_http.c
    network/sg_curl_loop.c
    network/sg_headers.c

    download/sg_download.c
    download/sg_segment.c
    download/sg_resume.c
    download/sg_retry.c
    download/sg_progress.c
    download/sg_state.c

    queue/sg_queue.c
    queue/sg_scheduler.c

    storage/sg_database.c
    storage/sg_migrations.c
    storage/sg_repository.c
    storage/sg_file_writer.c
)

target_include_directories(swiftget_core
    PUBLIC
        ${PROJECT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(swiftget_core
    PUBLIC
        CURL::libcurl
        SQLite::SQLite3
        PkgConfig::GLIB
        Threads::Threads
        sg_options
)

if(SG_BUILD_GUI)
    pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)

    add_executable(swiftget
        main.c
        ui/sg_main_window.c
        ui/sg_downloads_view.c
        ui/sg_download_row.c
        ui/sg_add_download.c
        ui/sg_settings_view.c
        ui/sg_ui_events.c
    )

    target_link_libraries(swiftget
        PRIVATE
            swiftget_core
            PkgConfig::GTK4
    )
endif()