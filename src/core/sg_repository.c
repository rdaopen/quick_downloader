
#define G_LOG_DOMAIN "SwiftGet-Repository"

#include "swiftget/sg_repository.h"
#include "sg_database_private.h"

#define DOWNLOAD_COLUMNS \
    "id, url, filename, destination, status, " \
    "total_bytes, downloaded_bytes, etag, " \
    "last_modified, error_message, " \
    "created_at, updated_at"

static gint64
current_timestamp(void)
{
    return g_get_real_time() / G_USEC_PER_SEC;
}

static sqlite3_stmt *
prepare(
    SgDatabase *database,
    const gchar *sql,
    GError **error
)
{
    sqlite3_stmt *stmt = NULL;

    int result = sqlite3_prepare_v2(
        database->handle,
        sql,
        -1,
        &stmt,
        NULL
    );

    if (result != SQLITE_OK) {
        sg_database_set_sql_error(database, error);
        return NULL;
    }

    return stmt;
}

static gchar *
read_text(sqlite3_stmt *stmt, int column)
{
    return g_strdup(
        (const gchar *) sqlite3_column_text(
            stmt,
            column
        )
    );
}

static SgDownload *
read_download(sqlite3_stmt *stmt)
{
    SgDownload *download = g_new0(SgDownload, 1);

    download->id = sqlite3_column_int64(stmt, 0);
    download->url = read_text(stmt, 1);
    download->filename = read_text(stmt, 2);
    download->destination = read_text(stmt, 3);

    download->status = (SgDownloadStatus)
        sqlite3_column_int(stmt, 4);

    download->total_bytes =
        sqlite3_column_int64(stmt, 5);

    download->downloaded_bytes =
        sqlite3_column_int64(stmt, 6);

    download->etag = read_text(stmt, 7);
    download->last_modified = read_text(stmt, 8);
    download->error_message = read_text(stmt, 9);

    download->created_at =
        sqlite3_column_int64(stmt, 10);

    download->updated_at =
        sqlite3_column_int64(stmt, 11);

    return download;
}

void
sg_download_free(SgDownload *download)
{
    if (download == NULL) {
        return;
    }

    g_free(download->url);
    g_free(download->filename);
    g_free(download->destination);
    g_free(download->etag);
    g_free(download->last_modified);
    g_free(download->error_message);
    g_free(download);
}

static void
download_destroy(gpointer data)
{
    sg_download_free(data);
}

static void
set_not_found(gint64 id, GError **error)
{
    g_set_error(
        error,
        SG_DATABASE_ERROR,
        SG_DATABASE_ERROR_NOT_FOUND,
        "Download %" G_GINT64_FORMAT " not found",
        id
    );
}

gint64
sg_repository_insert(
    SgDatabase *database,
    const gchar *url,
    const gchar *filename,
    const gchar *destination,
    GError **error
)
{
    if (url == NULL || *url == '\0' ||
        filename == NULL || *filename == '\0' ||
        destination == NULL || *destination == '\0') {
        g_set_error_literal(
            error,
            SG_DATABASE_ERROR,
            SG_DATABASE_ERROR_INVALID_ARGUMENT,
            "URL, filename and destination are required"
        );

        return -1;
    }

    const gchar *sql =
        "INSERT INTO downloads ("
        "url, filename, destination,"
        "created_at, updated_at"
        ") VALUES (?, ?, ?, ?, ?);";

    sqlite3_stmt *stmt = prepare(
        database, sql, error
    );

    if (stmt == NULL) {
        return -1;
    }

    gint64 now = current_timestamp();
    gint64 id = -1;

    if (sqlite3_bind_text(
            stmt, 1, url, -1, SQLITE_TRANSIENT
        ) != SQLITE_OK ||
        sqlite3_bind_text(
            stmt, 2, filename, -1, SQLITE_TRANSIENT
        ) != SQLITE_OK ||
        sqlite3_bind_text(
            stmt, 3, destination, -1, SQLITE_TRANSIENT
        ) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 4, now) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 5, now) != SQLITE_OK) {

        sg_database_set_sql_error(database, error);
        goto cleanup;
    }

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sg_database_set_sql_error(database, error);
        goto cleanup;
    }

    id = sqlite3_last_insert_rowid(database->handle);

cleanup:
    sqlite3_finalize(stmt);
    return id;
}

SgDownload *
sg_repository_get(
    SgDatabase *database,
    gint64 id,
    GError **error
)
{
    const gchar *sql =
        "SELECT " DOWNLOAD_COLUMNS
        " FROM downloads WHERE id = ?;";

    sqlite3_stmt *stmt = prepare(
        database, sql, error
    );

    if (stmt == NULL) {
        return NULL;
    }

    SgDownload *download = NULL;

    if (sqlite3_bind_int64(stmt, 1, id) != SQLITE_OK) {
        sg_database_set_sql_error(database, error);
        goto cleanup;
    }

    int result = sqlite3_step(stmt);

    if (result == SQLITE_ROW) {
        download = read_download(stmt);
    } else if (result == SQLITE_DONE) {
        set_not_found(id, error);
    } else {
        sg_database_set_sql_error(database, error);
    }

cleanup:
    sqlite3_finalize(stmt);
    return download;
}

GPtrArray *
sg_repository_list(
    SgDatabase *database,
    GError **error
)
{
    const gchar *sql =
        "SELECT " DOWNLOAD_COLUMNS
        " FROM downloads"
        " ORDER BY created_at DESC, id DESC;";

    sqlite3_stmt *stmt = prepare(
        database, sql, error
    );

    if (stmt == NULL) {
        return NULL;
    }

    GPtrArray *downloads =
        g_ptr_array_new_with_free_func(
            download_destroy
        );

    int result;

    while ((result = sqlite3_step(stmt)) == SQLITE_ROW) {
        g_ptr_array_add(
            downloads,
            read_download(stmt)
        );
    }

    if (result != SQLITE_DONE) {
        sg_database_set_sql_error(database, error);
        g_ptr_array_unref(downloads);
        downloads = NULL;
    }

    sqlite3_finalize(stmt);

    return downloads;
}

gboolean
sg_repository_update_progress(
    SgDatabase *database,
    gint64 id,
    SgDownloadStatus status,
    gint64 total_bytes,
    gint64 downloaded_bytes,
    GError **error
)
{
    if (status < SG_DOWNLOAD_QUEUED ||
        status > SG_DOWNLOAD_CANCELLED ||
        total_bytes < -1 ||
        downloaded_bytes < 0 ||
        (total_bytes >= 0 &&
         downloaded_bytes > total_bytes)) {

        g_set_error_literal(
            error,
            SG_DATABASE_ERROR,
            SG_DATABASE_ERROR_INVALID_ARGUMENT,
            "Invalid download progress"
        );

        return FALSE;
    }

    const gchar *sql =
        "UPDATE downloads SET "
        "status = ?, total_bytes = ?, "
        "downloaded_bytes = ?, updated_at = ? "
        "WHERE id = ?;";

    sqlite3_stmt *stmt = prepare(
        database, sql, error
    );

    if (stmt == NULL) {
        return FALSE;
    }

    gboolean success = FALSE;

    if (sqlite3_bind_int(
            stmt, 1, (int) status
        ) != SQLITE_OK ||
        sqlite3_bind_int64(
            stmt, 2, total_bytes
        ) != SQLITE_OK ||
        sqlite3_bind_int64(
            stmt, 3, downloaded_bytes
        ) != SQLITE_OK ||
        sqlite3_bind_int64(
            stmt, 4, current_timestamp()
        ) != SQLITE_OK ||
        sqlite3_bind_int64(
            stmt, 5, id
        ) != SQLITE_OK) {

        sg_database_set_sql_error(database, error);
        goto cleanup;
    }

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sg_database_set_sql_error(database, error);
        goto cleanup;
    }

    if (sqlite3_changes(database->handle) == 0) {
        set_not_found(id, error);
        goto cleanup;
    }

    success = TRUE;

cleanup:
    sqlite3_finalize(stmt);
    return success;
}

gboolean
sg_repository_delete(
    SgDatabase *database,
    gint64 id,
    GError **error
)
{
    sqlite3_stmt *stmt = prepare(
        database,
        "DELETE FROM downloads WHERE id = ?;",
        error
    );

    if (stmt == NULL) {
        return FALSE;
    }

    gboolean success = FALSE;

    if (sqlite3_bind_int64(stmt, 1, id) != SQLITE_OK) {
        sg_database_set_sql_error(database, error);
        goto cleanup;
    }

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sg_database_set_sql_error(database, error);
        goto cleanup;
    }

    if (sqlite3_changes(database->handle) == 0) {
        set_not_found(id, error);
        goto cleanup;
    }

    success = TRUE;

cleanup:
    sqlite3_finalize(stmt);
    return success;
}
