#define G_LOG_DOMAIN "SwiftGet-Database"

#include "sg_database_private.h"

#include <errno.h>
#include <glib/gstdio.h>

#define SG_SCHEMA_VERSION 1

G_DEFINE_QUARK(
    sg-database-error-quark,
    sg_database_error
)

void
sg_database_set_sql_error(
    SgDatabase *database,
    GError **error
)
{
    g_set_error(
        error,
        SG_DATABASE_ERROR,
        SG_DATABASE_ERROR_SQL,
        "%s",
        sqlite3_errmsg(database->handle)
    );
}

gboolean
sg_database_exec(
    SgDatabase *database,
    const gchar *sql,
    GError **error
)
{
    char *message = NULL;

    int result = sqlite3_exec(
        database->handle,
        sql,
        NULL,
        NULL,
        &message
    );

    if (result != SQLITE_OK) {
        g_set_error(
            error,
            SG_DATABASE_ERROR,
            SG_DATABASE_ERROR_SQL,
            "%s",
            message != NULL
                ? message
                : sqlite3_errmsg(database->handle)
        );

        sqlite3_free(message);
        return FALSE;
    }

    sqlite3_free(message);
    return TRUE;
}

gint
sg_database_get_schema_version(
    SgDatabase *database,
    GError **error
)
{
    sqlite3_stmt *stmt = NULL;

    int result = sqlite3_prepare_v2(
        database->handle,
        "PRAGMA user_version;",
        -1,
        &stmt,
        NULL
    );

    if (result != SQLITE_OK) {
        sg_database_set_sql_error(database, error);
        return -1;
    }

    result = sqlite3_step(stmt);

    if (result != SQLITE_ROW) {
        sg_database_set_sql_error(database, error);
        sqlite3_finalize(stmt);
        return -1;
    }

    gint version = sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);

    return version;
}

static gboolean
migrate_v1(
    SgDatabase *database,
    GError **error
)
{
    const gchar *sql =
        "CREATE TABLE downloads ("
        " id INTEGER PRIMARY KEY,"
        " url TEXT NOT NULL,"
        " filename TEXT NOT NULL,"
        " destination TEXT NOT NULL,"
        " status INTEGER NOT NULL DEFAULT 0"
        "   CHECK(status BETWEEN 0 AND 7),"
        " total_bytes INTEGER NOT NULL DEFAULT -1"
        "   CHECK(total_bytes >= -1),"
        " downloaded_bytes INTEGER NOT NULL DEFAULT 0"
        "   CHECK(downloaded_bytes >= 0),"
        " etag TEXT,"
        " last_modified TEXT,"
        " error_message TEXT,"
        " created_at INTEGER NOT NULL,"
        " updated_at INTEGER NOT NULL,"
        " CHECK(total_bytes = -1 OR"
        "       downloaded_bytes <= total_bytes)"
        ");"

        "CREATE TABLE segments ("
        " id INTEGER PRIMARY KEY,"
        " download_id INTEGER NOT NULL,"
        " segment_index INTEGER NOT NULL"
        "   CHECK(segment_index >= 0),"
        " start_byte INTEGER NOT NULL"
        "   CHECK(start_byte >= 0),"
        " end_byte INTEGER NOT NULL,"
        " written_bytes INTEGER NOT NULL DEFAULT 0,"
        " status INTEGER NOT NULL DEFAULT 0,"
        " CHECK(end_byte >= start_byte),"
        " CHECK(written_bytes >= 0),"
        " CHECK(written_bytes <= end_byte - start_byte + 1),"
        " UNIQUE(download_id, segment_index),"
        " FOREIGN KEY(download_id)"
        "   REFERENCES downloads(id)"
        "   ON DELETE CASCADE"
        ");"

        "CREATE INDEX idx_downloads_status"
        " ON downloads(status);"

        "CREATE INDEX idx_downloads_created"
        " ON downloads(created_at);"

        "PRAGMA user_version = 1;";

    return sg_database_exec(database, sql, error);
}

static gboolean
run_migrations(
    SgDatabase *database,
    GError **error
)
{
    if (!sg_database_exec(
            database,
            "BEGIN IMMEDIATE;",
            error)) {
        return FALSE;
    }

    gint version = sg_database_get_schema_version(
        database,
        error
    );

    if (version < 0) {
        goto rollback;
    }

    if (version > SG_SCHEMA_VERSION) {
        g_set_error(
            error,
            SG_DATABASE_ERROR,
            SG_DATABASE_ERROR_MIGRATION,
            "Unsupported database schema version: %d",
            version
        );

        goto rollback;
    }

    if (version == 0) {
        if (!migrate_v1(database, error)) {
            goto rollback;
        }
    }

    if (!sg_database_exec(
            database,
            "COMMIT;",
            error)) {
        goto rollback;
    }

    return TRUE;

rollback:
    sg_database_exec(database, "ROLLBACK;", NULL);
    return FALSE;
}

SgDatabase *
sg_database_open(
    const gchar *path,
    GError **error
)
{
    g_return_val_if_fail(path != NULL, NULL);

    SgDatabase *database = g_new0(SgDatabase, 1);

    int result = sqlite3_open_v2(
        path,
        &database->handle,
        SQLITE_OPEN_READWRITE |
        SQLITE_OPEN_CREATE |
        SQLITE_OPEN_FULLMUTEX,
        NULL
    );

    if (result != SQLITE_OK) {
        g_set_error(
            error,
            SG_DATABASE_ERROR,
            SG_DATABASE_ERROR_OPEN,
            "Cannot open database: %s",
            database->handle != NULL
                ? sqlite3_errmsg(database->handle)
                : sqlite3_errstr(result)
        );

        sg_database_close(database);
        return NULL;
    }

    result = sqlite3_busy_timeout(
        database->handle,
        5000
    );

    if (result != SQLITE_OK) {
        sg_database_set_sql_error(database, error);
        sg_database_close(database);
        return NULL;
    }

    if (!sg_database_exec(
            database,
            "PRAGMA foreign_keys = ON;"
            "PRAGMA journal_mode = WAL;"
            "PRAGMA synchronous = FULL;",
            error)) {
        sg_database_close(database);
        return NULL;
    }

    if (!run_migrations(database, error)) {
        sg_database_close(database);
        return NULL;
    }

    g_debug("Database opened: %s", path);

    return database;
}

SgDatabase *
sg_database_open_default(GError **error)
{
    gchar *directory = g_build_filename(
        g_get_user_data_dir(),
        "swiftget",
        NULL
    );

    if (g_mkdir_with_parents(directory, 0700) != 0) {
        int saved_errno = errno;

        g_set_error(
            error,
            SG_DATABASE_ERROR,
            SG_DATABASE_ERROR_IO,
            "Cannot create data directory: %s",
            g_strerror(saved_errno)
        );

        g_free(directory);
        return NULL;
    }

    gchar *path = g_build_filename(
        directory,
        "swiftget.db",
        NULL
    );

    SgDatabase *database = sg_database_open(
        path,
        error
    );

    g_free(path);
    g_free(directory);

    return database;
}

void
sg_database_close(SgDatabase *database)
{
    if (database == NULL) {
        return;
    }

    if (database->handle != NULL) {
        sqlite3_close_v2(database->handle);
    }

    g_free(database);

    g_debug("Database closed");
}
