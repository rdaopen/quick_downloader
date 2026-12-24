#define G_LOG_DOMAIN "SwiftGet-Core"

#include "swiftget/sg_core.h"
#include "swiftget/sg_version.h"

#include <curl/curl.h>
#include <sqlite3.h>

static gboolean initialized = FALSE;

gboolean
sg_core_init(void)
{
    if (initialized) {
        return TRUE;
    }

    CURLcode curl_result = curl_global_init(
        CURL_GLOBAL_DEFAULT
    );

    if (curl_result != CURLE_OK) {
        g_warning(
            "libcurl initialization failed: %s",
            curl_easy_strerror(curl_result)
        );

        return FALSE;
    }

    int sqlite_result = sqlite3_initialize();

    if (sqlite_result != SQLITE_OK) {
        g_warning(
            "SQLite initialization failed: %s",
            sqlite3_errstr(sqlite_result)
        );

        curl_global_cleanup();
        return FALSE;
    }

    initialized = TRUE;

    g_message(
        "SwiftGet Core %s initialized",
        SG_VERSION_STRING
    );

    g_debug("libcurl: %s", curl_version());
    g_debug("SQLite: %s", sqlite3_libversion());

    return TRUE;
}

void
sg_core_shutdown(void)
{
    if (!initialized) {
        return;
    }

    sqlite3_shutdown();
    curl_global_cleanup();

    initialized = FALSE;

    g_message("SwiftGet Core shut down");
}

gboolean
sg_core_is_initialized(void)
{
    return initialized;
}

const gchar *
sg_core_get_version(void)
{
    return SG_VERSION_STRING;
}
