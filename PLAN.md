# SwiftGet --- Cross-Platform Download Manager

## Technical Plan, Implementation Roadmap, and Project Skeleton

**Document version:** 1.0\
**Project status:** Architecture baseline\
**Primary language:** C17\
**Desktop UI:** GTK4\
**Networking:** libcurl Multi Socket API integrated with GLib\
**Platforms:** Linux, Windows, macOS

------------------------------------------------------------------------

## 1. Project overview

SwiftGet is a lightweight desktop download manager for Linux, Windows,
and macOS. Its initial feature set focuses on reliable HTTP/HTTPS
downloads, progress reporting, pause/resume, recovery after application
restart, and optional segmented downloading when the server supports
byte ranges.

The application is designed as a reusable C download library with a GTK4
desktop interface on top. The download engine must not depend on GTK.
This keeps the core independently testable and makes it possible to add
a command-line client or another frontend later.

### Product goals

1.  Provide reliable HTTP and HTTPS file downloads.
2.  Support multiple simultaneous downloads.
3.  Support pause, resume, cancellation, and retry.
4.  Recover incomplete downloads after application restart.
5.  Use parallel byte-range requests when the server supports them and
    when doing so is beneficial.
6.  Keep memory usage bounded and avoid unnecessary background services.
7.  Provide a consistent desktop application on Linux, Windows, and
    macOS.
8.  Support browser-assisted URL handoff in a later milestone.
9.  Support direct media downloads and authorized streaming formats in a
    later milestone.

### Non-goals for the first release

-   Circumventing DRM, authentication barriers, or service access
    controls.
-   Guaranteeing that every website or video platform can be downloaded.
-   Replacing a browser's built-in download manager in every situation.
-   Automatically executing downloaded files.
-   Building a cloud synchronization service.

------------------------------------------------------------------------

## 2. Recommended technology stack

  -----------------------------------------------------------------------
  Area                    Technology              Role
  ----------------------- ----------------------- -----------------------
  Language                C17                     Application and
                                                  download engine

  UI                      GTK4                    Cross-platform desktop
                                                  interface

  Application/event loop  GLib and GIO            Main context, timers,
                                                  sources, utilities

  Networking              libcurl                 HTTP/HTTPS transfers

  Concurrent transfers    libcurl Multi Socket    Drive multiple
                          API                     transfers from GLib

  Database                SQLite                  Download records,
                                                  segment state, settings

  Build system            CMake                   Cross-platform builds

  Build generator         Ninja                   Fast local builds

  Tests                   CTest                   Unit and integration
                                                  test runner

  JSON                    yyjson or GLib JSON     Optional configuration
                          support                 and IPC

  TLS                     libcurl TLS backend     Certificate validation
                                                  and secure transport
  -----------------------------------------------------------------------

### Important event-loop decision

Use **libcurl Multi Socket API integrated with GLib**. GTK4 already runs
on GLib's main loop, so a separate libuv event loop is unnecessary for
the initial design.

The integration uses:

-   `CURLMOPT_SOCKETFUNCTION` to learn which sockets libcurl wants
    monitored.
-   `CURLMOPT_TIMERFUNCTION` to schedule libcurl timeouts.
-   GLib socket sources to monitor readability and writability.
-   `curl_multi_socket_action()` to advance transfers when sockets or
    timers become ready.
-   `curl_multi_info_read()` to collect completed transfers.

Do not call blocking `curl_easy_perform()` from GTK callbacks.

### Dependency policy

Keep dependencies limited. Prefer GLib/GIO facilities when they already
solve a problem. Do not add a second event loop, threading framework, or
JSON library without a concrete requirement.

For the first prototype, use the platform package manager or a
documented dependency manager. Pin and document tested dependency
versions before creating release builds.

------------------------------------------------------------------------

## 3. High-level architecture

``` text
+---------------------------------------------------------+
|                    GTK4 Desktop UI                      |
|  Main Window | Download List | Add URL | Settings       |
+----------------------------+----------------------------+
                             |
                             | Application services / events
                             v
+---------------------------------------------------------+
|                 Application Services                    |
| Download Manager | Queue | Scheduler | Configuration     |
+----------------------------+----------------------------+
                             |
                             v
+---------------------------------------------------------+
|                  libswiftget Core                       |
|                                                         |
| HTTP Client | Segment Manager | Resume Manager          |
| Retry Logic | Progress       | File Writer              |
| Persistence | Media Adapters (later milestone)          |
+----------------------------+----------------------------+
                             |
              +--------------+--------------+
              |              |              |
              v              v              v
           libcurl         SQLite       Filesystem
              |
              v
         HTTP / HTTPS
```

### Layer responsibilities

#### GTK presentation layer

-   Displays download records and progress.
-   Collects user input.
-   Sends commands to application services.
-   Receives application events on the GTK main context.
-   Does not issue HTTP requests or write download data itself.

#### Application services

-   Coordinates download lifecycle.
-   Enforces state transitions.
-   Coordinates the download queue.
-   Applies global and per-download limits.
-   Connects the core engine to the UI and persistence.

#### Download core (`libswiftget`)

-   Performs HTTP/HTTPS transfers.
-   Manages segmented transfers.
-   Handles retries and resume validation.
-   Writes file data safely.
-   Reports progress and completion events.
-   Does not depend on GTK.

#### Persistence

-   Stores download metadata and segment state.
-   Uses prepared statements and transactions.
-   Performs migrations as the schema evolves.
-   Does not expose SQLite details to GTK widgets.

#### Platform layer

-   Provides operating-system-specific file, notification, and
    integration functions where GLib/GIO is insufficient.
-   Keeps Windows, macOS, and Linux implementation details out of common
    modules.

------------------------------------------------------------------------

## 4. Core functional requirements

### 4.1 First release: essential downloads

  -----------------------------------------------------------------------
  ID                      Requirement             Priority
  ----------------------- ----------------------- -----------------------
  FR-001                  Add a download from an  Must
                          HTTP/HTTPS URL          

  FR-002                  Choose filename and     Must
                          destination             

  FR-003                  Display progress,       Must
                          downloaded bytes, total 
                          bytes, and speed        

  FR-004                  Pause a download        Must

  FR-005                  Resume a paused         Must
                          download when the       
                          server resource is      
                          still compatible        

  FR-006                  Cancel a download       Must

  FR-007                  Retry a failed download Must

  FR-008                  Persist download        Must
                          metadata in SQLite      

  FR-009                  Recover incomplete      Must
                          downloads after restart 

  FR-010                  Run multiple downloads  Must
                          concurrently            

  FR-011                  Handle redirects,       Must
                          timeouts, and HTTP      
                          errors                  

  FR-012                  Handle disk-full and    Must
                          permission errors       

  FR-013                  Avoid loading entire    Must
                          files into memory       

  FR-014                  Provide a download      Should
                          history                 
  -----------------------------------------------------------------------

### 4.2 Acceleration

-   Detect whether the server supports byte-range requests.
-   Confirm that range responses are valid before writing segment data.
-   Divide eligible files into non-overlapping byte ranges.
-   Limit per-download and global connection counts.
-   Track progress independently for each segment.
-   Validate remote resource identity with ETag or Last-Modified where
    available.
-   Fall back to a single transfer if segmentation is unsupported or
    unsuitable.
-   Never claim that parallel connections always increase speed; actual
    throughput depends on the server and network.

### 4.3 Later features

-   Download categories and automatic folders.
-   Scheduling.
-   Bandwidth limits.
-   Clipboard URL detection.
-   Browser extensions and Native Messaging.
-   Direct media file detection.
-   Authorized HLS/DASH handling.
-   Checksums.
-   Notifications.
-   Import/export.
-   Automatic updates.

Media functionality must respect copyright, service terms,
authentication boundaries, and DRM restrictions.

------------------------------------------------------------------------

## 5. Download lifecycle and state machine

Use a single authoritative state machine in the application core.

``` text
QUEUED
  |
  v
PREPARING -----> FAILED
  |
  v
DOWNLOADING
  |       |       |
  |       |       +------> FAILED
  |       |
  |       +--------------> COMPLETED
  |
  v
PAUSING
  |
  v
PAUSED
  |
  +------> QUEUED (resume)

QUEUED / PAUSED / FAILED ------> CANCELLED
FAILED ------------------------> QUEUED (retry)
```

Rules:

-   Reject invalid state transitions.
-   A completed download cannot be paused or resumed.
-   Cancellation must stop scheduling new work and safely settle active
    work.
-   Pause must stop new segment scheduling, stop or suspend active
    transfers safely, flush pending writes, and persist progress.
-   Resume must revalidate the remote resource before continuing.
-   Application shutdown must stop new work and persist recoverable
    state.

------------------------------------------------------------------------

## 6. Download engine design

### 6.1 Transfer strategies

  -----------------------------------------------------------------------
  Strategy                Description             Use
  ----------------------- ----------------------- -----------------------
  Single stream           One HTTP transfer       Default and fallback

  Segmented               Multiple byte-range     Eligible files on
                          transfers               servers supporting
                                                  ranges

  Automatic               Probe and choose a      Recommended user-facing
                          suitable strategy       default
  -----------------------------------------------------------------------

### 6.2 Range validation

Before enabling segmented downloading:

1.  Obtain metadata using a suitable request.
2.  Determine the expected content length if available.
3.  Check range support.
4.  Record ETag and Last-Modified validators if supplied.
5.  Request a test range or validate the first segment response.
6.  Confirm that the response status and `Content-Range` match the
    requested interval.
7.  Ensure all segments refer to the same remote representation.

Do not rely on the `Accept-Ranges` header alone. Validate actual range
responses.

### 6.3 Segment boundaries

For a resource of size `S` split into `N` segments:

``` text
start(i) = floor(i * S / N)
end(i)   = floor((i + 1) * S / N) - 1
```

Ranges are inclusive. Verify arithmetic for overflow and ensure:

-   Every range is valid.
-   No ranges overlap.
-   No byte is omitted.
-   The final range ends at `S - 1`.

### 6.4 File writing

Create a file-writer abstraction that supports offset-based writes:

-   POSIX: `pwrite()` or an equivalent controlled implementation.
-   Windows: offset-based file I/O such as `WriteFile()` with an
    `OVERLAPPED` offset.
-   Alternative: use GIO if it provides a suitable, efficient
    cross-platform implementation.

Requirements:

-   Never allow segments to write overlapping byte ranges.
-   Handle partial writes.
-   Handle disk-full and permission errors.
-   Use bounded buffers.
-   Apply backpressure if disk writing falls behind network delivery.
-   Flush at checkpoints and before declaring a download safely paused
    or completed.
-   Use temporary/partial files and an explicit finalization step.

Do not assume that one `fwrite()` call writes the entire requested
buffer.

### 6.5 Backpressure and threading

The network callbacks must not block indefinitely on disk I/O.

Recommended flow:

``` text
libcurl callback
      |
      v
bounded write queue
      |
      v
file-writer worker
      |
      v
offset-based file write
      |
      v
completion / error event
```

If the write queue is full, pause the relevant transfer and resume it
when capacity is available. This keeps memory bounded.

Use a small, controlled worker pool rather than creating a thread for
every segment.

### 6.6 Progress reporting

Track:

-   Total bytes expected.
-   Bytes received.
-   Bytes committed to disk.
-   Current transfer speed.
-   Estimated remaining time when total size is known.
-   Per-segment progress.
-   Last progress timestamp.

Throttle UI progress events. Do not send a GTK update for every network
callback. A modest refresh interval, such as 4--10 updates per second
per active download, is a reasonable starting point to benchmark.

------------------------------------------------------------------------

## 7. Module boundaries and public interfaces

Use opaque structures in public headers. Keep implementation details
private.

### 7.1 Common types --- `include/swiftget/sg_types.h`

``` c
#ifndef SG_TYPES_H
#define SG_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SG_OK = 0,
    SG_ERROR_INVALID_ARGUMENT,
    SG_ERROR_OUT_OF_MEMORY,
    SG_ERROR_NETWORK,
    SG_ERROR_HTTP,
    SG_ERROR_FILE_IO,
    SG_ERROR_DATABASE,
    SG_ERROR_UNSUPPORTED,
    SG_ERROR_CANCELLED,
    SG_ERROR_CONFLICT,
    SG_ERROR_INTERNAL
} SGError;

typedef enum {
    SG_STATUS_QUEUED,
    SG_STATUS_PREPARING,
    SG_STATUS_DOWNLOADING,
    SG_STATUS_PAUSING,
    SG_STATUS_PAUSED,
    SG_STATUS_COMPLETED,
    SG_STATUS_FAILED,
    SG_STATUS_CANCELLED
} SGDownloadStatus;

typedef enum {
    SG_STRATEGY_AUTO,
    SG_STRATEGY_SINGLE,
    SG_STRATEGY_SEGMENTED
} SGDownloadStrategy;

typedef struct {
    uint64_t total_bytes;
    uint64_t downloaded_bytes;
    uint64_t speed_bytes_sec;
    uint64_t remaining_seconds;
    double percentage;
} SGProgress;

#endif
```

### 7.2 Download manager --- `include/swiftget/sg_download.h`

``` c
#ifndef SG_DOWNLOAD_H
#define SG_DOWNLOAD_H

#include "sg_types.h"

typedef struct SGDownloadManager SGDownloadManager;

typedef struct {
    const char *url;
    const char *destination;
    const char *filename;
    SGDownloadStrategy strategy;
    unsigned int max_connections;
    bool overwrite_existing;
} SGDownloadOptions;

typedef struct {
    void (*on_progress)(
        const char *download_id,
        const SGProgress *progress,
        void *userdata
    );

    void (*on_status)(
        const char *download_id,
        SGDownloadStatus status,
        void *userdata
    );

    void (*on_error)(
        const char *download_id,
        SGError error,
        const char *message,
        void *userdata
    );

    void (*on_completed)(
        const char *download_id,
        const char *filepath,
        void *userdata
    );

    void *userdata;
} SGDownloadCallbacks;

SGDownloadManager *sg_download_manager_new(
    const SGDownloadCallbacks *callbacks
);

void sg_download_manager_free(SGDownloadManager *manager);

SGError sg_download_add(
    SGDownloadManager *manager,
    const SGDownloadOptions *options,
    char **download_id
);

SGError sg_download_start(
    SGDownloadManager *manager,
    const char *download_id
);

SGError sg_download_pause(
    SGDownloadManager *manager,
    const char *download_id
);

SGError sg_download_resume(
    SGDownloadManager *manager,
    const char *download_id
);

SGError sg_download_cancel(
    SGDownloadManager *manager,
    const char *download_id
);

#endif
```

Document ownership rules for every returned pointer. In particular,
define who allocates and frees `download_id`, callback strings, and
manager objects. Do not leave ownership implicit in the final API.

### 7.3 Segment manager --- `include/swiftget/sg_segment.h`

``` c
#ifndef SG_SEGMENT_H
#define SG_SEGMENT_H

#include "sg_types.h"

typedef struct SGSegmentManager SGSegmentManager;

typedef enum {
    SG_SEGMENT_PENDING,
    SG_SEGMENT_ACTIVE,
    SG_SEGMENT_PAUSED,
    SG_SEGMENT_COMPLETED,
    SG_SEGMENT_FAILED
} SGSegmentStatus;

typedef struct {
    uint64_t start_byte;
    uint64_t end_byte;
    uint64_t downloaded_bytes;
    SGSegmentStatus status;
} SGSegmentInfo;

SGSegmentManager *sg_segment_manager_new(
    uint64_t file_size,
    unsigned int segment_count
);

void sg_segment_manager_free(SGSegmentManager *manager);

SGError sg_segment_manager_get(
    SGSegmentManager *manager,
    unsigned int index,
    SGSegmentInfo *info
);

SGError sg_segment_manager_update(
    SGSegmentManager *manager,
    unsigned int index,
    uint64_t downloaded_bytes
);

SGError sg_segment_manager_mark_completed(
    SGSegmentManager *manager,
    unsigned int index
);

unsigned int sg_segment_manager_count(
    SGSegmentManager *manager
);

#endif
```

### 7.4 Database --- `include/swiftget/sg_database.h`

``` c
#ifndef SG_DATABASE_H
#define SG_DATABASE_H

#include "sg_types.h"

typedef struct SGDatabase SGDatabase;

SGDatabase *sg_database_open(const char *database_path);
void sg_database_close(SGDatabase *database);

SGError sg_database_initialize(SGDatabase *database);

SGError sg_database_update_status(
    SGDatabase *database,
    const char *download_id,
    SGDownloadStatus status
);

SGError sg_database_update_progress(
    SGDatabase *database,
    const char *download_id,
    uint64_t downloaded_bytes
);

SGError sg_database_delete_download(
    SGDatabase *database,
    const char *download_id
);

#endif
```

The full repository should also contain interfaces for:

-   HTTP metadata probing.
-   GLib/libcurl socket integration.
-   File writing.
-   Resume validation.
-   Queue management.
-   Event dispatch.
-   Configuration.
-   Platform-specific services.

Keep these internal until their contracts are stable.

------------------------------------------------------------------------

## 8. Database schema

Use SQLite with schema versioning and migrations.

Initial schema:

``` sql
CREATE TABLE IF NOT EXISTS schema_version (
    version INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS downloads (
    id TEXT PRIMARY KEY,
    url TEXT NOT NULL,
    filename TEXT NOT NULL,
    destination TEXT NOT NULL,
    total_size INTEGER DEFAULT -1,
    downloaded_size INTEGER DEFAULT 0,
    mime_type TEXT,
    status INTEGER NOT NULL,
    strategy INTEGER NOT NULL,
    etag TEXT,
    last_modified TEXT,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL,
    completed_at INTEGER
);

CREATE TABLE IF NOT EXISTS segments (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    download_id TEXT NOT NULL,
    start_byte INTEGER NOT NULL,
    end_byte INTEGER NOT NULL,
    downloaded_bytes INTEGER DEFAULT 0,
    status INTEGER NOT NULL,
    FOREIGN KEY(download_id)
        REFERENCES downloads(id)
        ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_downloads_status
    ON downloads(status);

CREATE INDEX IF NOT EXISTS idx_segments_download
    ON segments(download_id);
```

Database requirements:

-   Enable foreign-key enforcement on every connection.
-   Use prepared statements.
-   Use transactions for related updates.
-   Use a migration system.
-   Avoid writing progress to SQLite for every received network chunk.
-   Persist at controlled checkpoints and on state transitions.
-   Store timestamps consistently, preferably as UTC Unix timestamps.
-   Validate unsigned C values before storing them in SQLite's signed
    64-bit integer fields.

------------------------------------------------------------------------

## 9. GTK4 interface plan

### Main window

``` text
+-----------------------------------------------------------+
| SwiftGet                                    [_] [ ] [X]   |
+------------------+----------------------------------------+
| Downloads        | All Downloads                          |
|                  |                                        |
| Downloading      | [+ Add Download]                       |
| Queued           |                                        |
| Completed        | Filename       Progress      Speed     |
| Failed           | -------------------------------------- |
|                  | video.mp4      ███████░░     4.2 MB/s   |
| Categories       | archive.zip    ████░░░░░     1.8 MB/s   |
|                  | document.pdf   Completed                |
| Scheduler        |                                        |
|                  |                                        |
| Settings         |                                        |
+------------------+----------------------------------------+
```

### GTK widget mapping

  UI element       GTK4 component
  ---------------- ----------------------------------------------------
  Application      `GtkApplication`
  Main window      `GtkApplicationWindow`
  Navigation       `GtkStack` and `GtkStackSidebar`, or a custom list
  Download list    `GtkListView`
  Download model   `GListModel` implementation
  Progress         `GtkProgressBar`
  Add download     `GtkDialog` or a separate `GtkWindow`
  Notifications    `GNotification` where supported

Use `GtkListView` and a model/factory approach for download history.
Avoid creating a permanent widget for every record.

### UI rules

-   GTK widgets are only accessed on the GTK main thread.
-   Core events are marshalled to the main context.
-   The UI sends commands to application services, not directly to
    libcurl.
-   Progress refresh is throttled.
-   Long histories are loaded efficiently.
-   The interface remains responsive during network and file operations.

------------------------------------------------------------------------

## 10. Project skeleton

Recommended repository layout:

``` text
swiftget/
│
├── CMakeLists.txt
├── CMakePresets.json
├── README.md
├── LICENSE
├── .gitignore
│
├── cmake/
│   ├── CompilerOptions.cmake
│   ├── Dependencies.cmake
│   └── Platform.cmake
│
├── include/
│   └── swiftget/
│       ├── sg_types.h
│       ├── sg_download.h
│       ├── sg_segment.h
│       ├── sg_database.h
│       ├── sg_queue.h
│       └── sg_events.h
│
├── src/
│   ├── CMakeLists.txt
│   ├── main.c
│   │
│   ├── common/
│   │   ├── sg_types.c
│   │   ├── sg_error.c
│   │   └── sg_logging.c
│   │
│   ├── core/
│   │   ├── sg_application.c
│   │   ├── sg_application.h
│   │   ├── sg_events.c
│   │   ├── sg_config.c
│   │   └── sg_lifecycle.c
│   │
│   ├── network/
│   │   ├── sg_http.c
│   │   ├── sg_http.h
│   │   ├── sg_curl_loop.c
│   │   ├── sg_curl_loop.h
│   │   └── sg_headers.c
│   │
│   ├── download/
│   │   ├── sg_download.c
│   │   ├── sg_download_internal.h
│   │   ├── sg_segment.c
│   │   ├── sg_resume.c
│   │   ├── sg_retry.c
│   │   ├── sg_progress.c
│   │   └── sg_state.c
│   │
│   ├── queue/
│   │   ├── sg_queue.c
│   │   └── sg_scheduler.c
│   │
│   ├── storage/
│   │   ├── sg_database.c
│   │   ├── sg_migrations.c
│   │   ├── sg_repository.c
│   │   └── sg_file_writer.c
│   │
│   ├── media/
│   │   ├── sg_media_detector.c
│   │   ├── sg_mime.c
│   │   └── sg_stream_adapter.c
│   │
│   ├── platform/
│   │   ├── sg_platform.h
│   │   ├── linux/
│   │   ├── windows/
│   │   └── macos/
│   │
│   └── ui/
│       ├── sg_main_window.c
│       ├── sg_main_window.h
│       ├── sg_downloads_view.c
│       ├── sg_download_row.c
│       ├── sg_add_download.c
│       ├── sg_settings_view.c
│       └── sg_ui_events.c
│
├── resources/
│   ├── icons/
│   ├── styles/
│   ├── ui/
│   └── swiftget.gresource.xml
│
├── tests/
│   ├── CMakeLists.txt
│   ├── unit/
│   │   ├── test_state.c
│   │   ├── test_segments.c
│   │   ├── test_queue.c
│   │   └── test_database.c
│   ├── integration/
│   │   ├── test_http_download.c
│   │   ├── test_resume.c
│   │   └── test_segmented_download.c
│   └── fixtures/
│       └── http_server/
│
├── packaging/
│   ├── linux/
│   ├── windows/
│   └── macos/
│
└── docs/
    ├── ARCHITECTURE.md
    ├── API.md
    ├── BUILDING.md
    ├── TESTING.md
    └── RELEASE.md
```

### Directory ownership

  Directory      Responsibility
  -------------- -----------------------------------------------
  `include/`     Stable public library headers
  `common/`      Shared types, errors, logging
  `core/`        Application orchestration and events
  `network/`     libcurl and HTTP functionality
  `download/`    Download lifecycle, segments, retries, resume
  `queue/`       Scheduling and concurrency limits
  `storage/`     SQLite and file writing
  `media/`       Later media-specific functionality
  `platform/`    Operating-system-specific code
  `ui/`          GTK4 interface
  `tests/`       Unit and integration tests
  `packaging/`   Platform installers and release configuration
  `docs/`        Project documentation

------------------------------------------------------------------------

## 11. Initial CMake configuration

### Root `CMakeLists.txt`

``` cmake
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
```

### `src/CMakeLists.txt`

``` cmake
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
```

This is a starter configuration. Add source files to the target as they
are implemented; do not create empty source files merely to satisfy the
list. For production, add platform-specific dependency discovery and
packaging configuration.

### Build presets

Create `CMakePresets.json`:

``` json
{
  "version": 6,
  "configurePresets": [
    {
      "name": "debug",
      "generator": "Ninja",
      "binaryDir": "${sourceDir}/build/debug",
      "cacheVariables": {
        "CMAKE_BUILD_TYPE": "Debug",
        "SG_BUILD_TESTS": "ON",
        "SG_BUILD_GUI": "ON"
      }
    },
    {
      "name": "release",
      "generator": "Ninja",
      "binaryDir": "${sourceDir}/build/release",
      "cacheVariables": {
        "CMAKE_BUILD_TYPE": "Release",
        "SG_BUILD_TESTS": "ON",
        "SG_BUILD_GUI": "ON"
      }
    },
    {
      "name": "engine-only",
      "generator": "Ninja",
      "binaryDir": "${sourceDir}/build/engine",
      "cacheVariables": {
        "CMAKE_BUILD_TYPE": "Release",
        "SG_BUILD_TESTS": "ON",
        "SG_BUILD_GUI": "OFF"
      }
    }
  ],
  "buildPresets": [
    {
      "name": "debug",
      "configurePreset": "debug"
    },
    {
      "name": "release",
      "configurePreset": "release"
    },
    {
      "name": "engine-only",
      "configurePreset": "engine-only"
    }
  ]
}
```

### Build commands

``` bash
# Configure debug build
cmake --preset debug

# Compile
cmake --build --preset debug

# Run tests
ctest --test-dir build/debug --output-on-failure

# Configure release build
cmake --preset release

# Compile release
cmake --build --preset release
```

The preset generator assumes Ninja is installed. If a platform uses
another generator, create a platform-specific preset or use the
appropriate CMake generator.

------------------------------------------------------------------------

## 12. Implementation roadmap

Build in milestones. Each milestone should produce a working, testable
result before the next begins.

  -----------------------------------------------------------------------
  Milestone               Scope                   Completion result
  ----------------------- ----------------------- -----------------------
  M1                      Repository, CMake,      Application launches
                          dependencies, GTK shell and core library builds

  M2                      SQLite schema and       Download records can be
                          repository              stored and retrieved

  M3                      libcurl Multi + GLib    Multiple HTTP transfers
                          integration             can progress without
                                                  blocking GTK

  M4                      Single-stream download  A file downloads with
                                                  accurate progress

  M5                      Pause, resume, retry,   Basic download
                          cancellation            lifecycle works

  M6                      Restart recovery        Incomplete downloads
                                                  recover safely

  M7                      Segment manager and     Eligible files can use
                          range transfers         parallel ranges

  M8                      GTK download dashboard  Users can manage
                                                  downloads visually

  M9                      Cross-platform          Linux, Windows, macOS
                          hardening               builds are tested

  M10                     Browser integration     Browser can hand URLs
                                                  to the desktop app

  M11                     Media functionality     Direct and authorized
                                                  streaming media support

  M12                     Release engineering     Installers, signing,
                                                  updates, documentation
  -----------------------------------------------------------------------

### Milestone details and acceptance criteria

#### M1 --- Foundation

Tasks:

-   Create repository and directory structure.
-   Add CMake configuration and presets.
-   Configure C17 compiler settings.
-   Add dependency discovery.
-   Initialize a GTK4 `GtkApplication`.
-   Add logging and error conventions.
-   Build a minimal core library.

Acceptance criteria:

-   Debug build succeeds.
-   GTK application opens and closes cleanly.
-   Core library can be built without the GUI.
-   No GTK dependency leaks into the core library.

#### M2 --- Persistence

Tasks:

-   Open SQLite database in the application's data directory.
-   Create schema and schema version.
-   Implement migrations.
-   Implement download repository.
-   Add prepared statements and transactions.
-   Enable foreign keys.

Acceptance criteria:

-   A download record can be inserted, updated, queried, and deleted.
-   Data survives application restart.
-   Database errors are reported cleanly.

#### M3 --- Network event loop

Tasks:

-   Initialize libcurl globally once.
-   Create a `CURLM` handle.
-   Implement socket callback.
-   Implement timer callback.
-   Register and update GLib socket sources.
-   Process `CURLM` completion messages.
-   Implement orderly shutdown.

Acceptance criteria:

-   Multiple test HTTP transfers progress concurrently.
-   GTK remains responsive.
-   Socket sources and timers are cleaned up.
-   No transfer is left active after shutdown.

#### M4 --- Single-stream download

Tasks:

-   Validate URL scheme.
-   Create destination and partial file safely.
-   Configure libcurl transfer.
-   Stream response data into bounded write buffers.
-   Track progress and speed.
-   Handle redirects and HTTP status codes.
-   Finalize the file on successful completion.

Acceptance criteria:

-   A test file downloads correctly.
-   File checksum matches the fixture.
-   Memory use remains bounded.
-   HTTP and filesystem errors are reported.

#### M5 --- Lifecycle controls

Tasks:

-   Implement state machine.
-   Implement pause and resume.
-   Implement cancellation.
-   Implement retry policy with bounded exponential backoff.
-   Persist state at safe checkpoints.

Acceptance criteria:

-   Invalid state transitions are rejected.
-   Pause does not corrupt the partial file.
-   Resume continues only when resource validation succeeds.
-   Cancellation releases resources.

#### M6 --- Restart recovery

Tasks:

-   Load incomplete downloads at startup.
-   Validate partial files and metadata.
-   Reconcile database progress with file state.
-   Revalidate ETag/Last-Modified where possible.
-   Requeue recoverable downloads.

Acceptance criteria:

-   An interrupted test download can recover after application restart.
-   Changed remote resources are not incorrectly appended to old partial
    data.
-   Missing or inconsistent partial files are handled safely.

#### M7 --- Segmented downloads

Tasks:

-   Probe range support.
-   Generate byte ranges.
-   Validate `206 Partial Content` and `Content-Range`.
-   Schedule bounded concurrent segments.
-   Write segments at correct offsets.
-   Persist segment state.
-   Fall back to single stream when needed.

Acceptance criteria:

-   Segment ranges have no gaps or overlaps.
-   Reassembled output matches the source checksum.
-   Unsupported servers use the fallback.
-   A failed segment can be retried independently when safe.

#### M8 --- GTK dashboard

Tasks:

-   Build navigation and main window.
-   Implement `GListModel` for downloads.
-   Build reusable download rows.
-   Add URL dialog.
-   Connect UI actions to application services.
-   Dispatch events on the GTK main context.
-   Add empty, loading, failed, and completed states.

Acceptance criteria:

-   Users can add, pause, resume, cancel, and remove downloads.
-   Progress updates do not freeze the UI.
-   Large download histories do not create excessive widgets.

#### M9 --- Cross-platform hardening

Tasks:

-   Build on Linux, Windows, and macOS.
-   Verify dependency discovery and linking.
-   Implement platform file and notification adapters.
-   Test path handling and permissions.
-   Test suspend/resume and shutdown behavior.
-   Add CI builds for all supported platforms.

Acceptance criteria:

-   All three platforms build from documented instructions.
-   Core integration tests pass.
-   Platform-specific defects are tracked and resolved.

#### M10--M12 --- Extensions and release

Add browser messaging, media support, scheduling, packaging, signing,
updates, and release documentation only after the core engine is stable.

------------------------------------------------------------------------

## 13. Testing strategy

### Unit tests

Test individual modules without the desktop UI:

-   State transition validation.
-   Segment boundary calculations.
-   Queue ordering and limits.
-   Progress calculations.
-   Retry delay calculations.
-   Database repository behavior.
-   Filename sanitization.

### Integration tests

Use a local configurable HTTP test server. It should be able to
simulate:

-   Normal downloads.
-   Range requests.
-   Incorrect range responses.
-   Redirects.
-   Slow transfers.
-   Connection drops.
-   Server errors.
-   Changed ETags.
-   Missing content lengths.

Do not make tests depend on public websites.

### Reliability tests

-   Pause and resume repeatedly.
-   Kill and restart the application during a transfer.
-   Simulate disk-full errors.
-   Simulate permission errors.
-   Cancel while a segment is active.
-   Shut down while the write queue contains pending data.
-   Run many downloads under configured limits.

### Tooling

Use where available:

-   AddressSanitizer.
-   UndefinedBehaviorSanitizer.
-   Valgrind.
-   CTest.
-   Platform-native profilers.
-   Static analysis such as `clang-tidy`.

------------------------------------------------------------------------

## 14. Security requirements

1.  Allow HTTP and HTTPS only in the initial version.
2.  Verify TLS certificates.
3.  Validate every redirect.
4.  Apply destination restrictions to browser-originated URLs to reduce
    SSRF and local-network abuse.
5.  Sanitize server-provided filenames.
6.  Prevent path traversal and unintended overwrite.
7.  Do not execute downloaded files automatically.
8.  Do not log authorization headers, cookies, or sensitive URL
    parameters.
9.  Use prepared SQL statements.
10. Validate integer conversions and file sizes.
11. Bound network buffers, write queues, and concurrent work.
12. Respect DRM, copyright, authentication requirements, and service
    terms.

------------------------------------------------------------------------

## 15. Performance goals

These are initial engineering targets to measure, not guaranteed
outcomes.

  Metric                     Initial target
  -------------------------- -----------------------------------------------
  Idle CPU                   Near zero after startup
  Idle memory                Aim below 100 MB; measure per platform
  UI responsiveness          No blocking during transfers
  Memory growth              Bounded by configured buffers and active work
  Concurrent downloads       Configurable
  Connections per download   Configurable and server-aware
  Recovery                   Safe recovery after restart
  File correctness           Verified against test checksums

Performance work should be evidence-driven. Measure release builds on
real hardware and compare single-stream and segmented transfers under
the same network conditions.

------------------------------------------------------------------------

## 16. Development workflow

### Branching

A simple approach:

-   `main`: stable, tested code.
-   `develop`: integration branch.
-   `feature/<name>`: individual features.
-   `fix/<name>`: bug fixes.

### Coding conventions

-   Use C17.
-   Use consistent `sg_` prefixes for project symbols.
-   Keep public headers in `include/swiftget/`.
-   Keep private structures in source or internal headers.
-   Document ownership and lifetime of pointers.
-   Check return values from system and library calls.
-   Use one cleanup path for functions with multiple resources.
-   Avoid global mutable state.
-   Do not expose GTK or CURL types through public core APIs unless
    essential.
-   Keep functions focused and modules independently testable.

### Definition of done

A feature is complete only when:

1.  Its implementation is present.
2.  Error paths are handled.
3.  Ownership and cleanup are correct.
4.  Tests cover normal and failure cases.
5.  Documentation is updated.
6.  The build passes on supported development platforms.
7.  No known data-corruption issue remains.

------------------------------------------------------------------------

## 17. First two weeks: practical task list

This is the recommended starting sequence.

### Week 1 --- Build foundation

**Day 1** - Create Git repository. - Create project directories. - Add
root CMake configuration. - Add debug and release presets.

**Day 2** - Install GTK4, GLib, libcurl, SQLite, CMake, and Ninja. -
Verify dependency discovery. - Build a minimal C17 executable.

**Day 3** - Create `GtkApplication`. - Build an empty main window. - Add
logging and error types.

**Day 4** - Implement SQLite connection. - Create initial schema. - Add
schema versioning.

**Day 5** - Implement download repository. - Add database unit tests. -
Confirm engine-only build works.

### Week 2 --- First network transfer

**Day 6** - Initialize libcurl. - Create and configure the Multi handle.

**Day 7** - Implement GLib socket monitoring. - Implement libcurl timer
integration.

**Day 8** - Implement a single HTTP transfer. - Add a bounded write
queue and file writer.

**Day 9** - Add progress tracking and completion events. - Test
redirects and HTTP failures.

**Day 10** - Run integration tests. - Verify output checksums. - Profile
memory and responsiveness. - Document known limitations.

At the end of this sequence, the project should have a working
foundation and a basic transfer prototype. Pause/resume and segmented
downloading follow in subsequent milestones.

------------------------------------------------------------------------

## 18. Release strategy

  Release   Scope
  --------- ------------------------------------------
  0.1       Buildable shell and single-stream engine
  0.2       Pause, resume, persistence, recovery
  0.3       Segmented downloads
  0.4       Complete GTK desktop interface
  0.5       Browser integration
  0.6       Media functionality
  0.9       Feature-complete beta
  1.0       Stable cross-platform release

Use platform-appropriate packaging:

-   Linux: AppImage and distribution packages such as `.deb` and `.rpm`.
-   Windows: signed installer, such as MSI or an appropriate setup
    executable.
-   macOS: signed and notarized application bundle and DMG.

Plan code signing, dependency bundling, and update verification before
public release.

------------------------------------------------------------------------

## 19. Final architectural decisions

The following decisions form the project baseline:

  Decision            Selected approach
  ------------------- --------------------------------
  Main language       C17
  Desktop toolkit     GTK4
  Application model   GtkApplication
  Event loop          GLib
  Networking          libcurl Multi Socket API
  Database            SQLite
  Core architecture   Modular reusable C library
  File writing        Bounded asynchronous writer
  UI model            GTK list model / GListModel
  Build system        CMake + Ninja
  Test framework      CTest with local HTTP fixtures
  Platforms           Linux, Windows, macOS

## 20. Immediate next action

Start with **Milestone 1: Foundation**.

Do not begin browser extensions, media extraction, scheduling, or
advanced UI work yet. First establish a clean build, a functioning GTK
window, a working SQLite database, and a core library that can compile
without GTK.

Then implement the libcurl Multi + GLib event loop and prove that one
ordinary file can download correctly.

Once that vertical slice works, the rest of the architecture can be
built incrementally and tested against a stable foundation.

------------------------------------------------------------------------

**Project principle:** Build a reliable, reusable C download engine
first. Treat GTK as a client of that engine. Optimize based on
measurements, preserve file correctness above all else, and add advanced
features only after the core lifecycle is dependable.
