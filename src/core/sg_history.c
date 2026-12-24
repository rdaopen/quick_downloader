#include "swiftget/sg_history.h"
#include <gio/gio.h>
#include <sqlite3.h>

void
sg_history_item_free(SgHistoryItem *i)
{
    if (i == NULL) return;
    g_free(i->url);
    g_free(i->filename);
    g_free(i->destination);
    g_free(i);
}

static void
sql_error(sqlite3 *db, GError **error, const gchar *what)
{
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: %s", what,
                db != NULL ? sqlite3_errmsg(db) : "SQLite unavailable");
}

/* Same fixed identifier whitelist used by M6. Never interpolate SQL supplied
 * by a caller. Historical M2 storage holds a directory and filename. */
static gchar *
directory_column(sqlite3 *db, GError **error)
{
    static const gchar *names[] = { "destination", "directory", "destination_dir",
        "download_dir", "save_directory", "save_dir", "directory_path" };
    sqlite3_stmt *q = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info(downloads)", -1, &q, NULL) != SQLITE_OK) {
        sql_error(db, error, "Cannot inspect downloads schema");
        return NULL;
    }
    gchar *found = NULL;
    gint step;
    while ((step = sqlite3_step(q)) == SQLITE_ROW) {
        const gchar *name = (const gchar *) sqlite3_column_text(q, 1);
        for (guint i = 0; i < G_N_ELEMENTS(names); i++)
            if (found == NULL && g_strcmp0(name, names[i]) == 0) found = g_strdup(names[i]);
    }
    sqlite3_finalize(q);
    if (step != SQLITE_DONE) {
        g_free(found);
        sql_error(db, error, "Cannot read downloads schema");
        return NULL;
    }
    if (found == NULL)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "Unrecognized downloads directory column");
    return found;
}

static gchar *
column_text(sqlite3_stmt *q, gint c)
{
    return g_strdup((const gchar *) sqlite3_column_text(q, c));
}

GPtrArray *
sg_history_page(const gchar *path, gint64 before_id, guint limit, GError **error)
{
    if (path == NULL || *path == '\0' || before_id < 0 || limit < 1 || limit > 1000) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "History requires a database path and page size 1–1000");
        return NULL;
    }
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    GPtrArray *results = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        sql_error(db, error, "Cannot open download history");
        goto done;
    }
    /* Do not block the GTK thread for seconds if another writer is holding
     * the DB; a failed read can be retried via Load more. */
    sqlite3_busy_timeout(db, 100);
    gchar *column = directory_column(db, error);
    if (column == NULL) goto done;
    gchar *sql = g_strdup_printf(
        "SELECT id,status,url,filename,\"%s\",total_bytes,downloaded_bytes "
        "FROM downloads WHERE id>0 %s ORDER BY id DESC LIMIT ?2",
        column, before_id == 0 ? "" : "AND id<?1");
    g_free(column);
    gint rc = sqlite3_prepare_v2(db, sql, -1, &q, NULL);
    g_free(sql);
    if (rc != SQLITE_OK || sqlite3_bind_int64(q, 1, before_id) != SQLITE_OK ||
        sqlite3_bind_int(q, 2, (gint) limit) != SQLITE_OK) {
        sql_error(db, error, "Cannot query download history");
        goto done;
    }
    results = g_ptr_array_new_with_free_func((GDestroyNotify) sg_history_item_free);
    while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
        SgHistoryItem *i = g_new0(SgHistoryItem, 1);
        i->id = sqlite3_column_int64(q, 0);
        i->status = sqlite3_column_int(q, 1);
        i->url = column_text(q, 2);
        i->filename = column_text(q, 3);
        gchar *dir = column_text(q, 4);
        gchar *base = i->filename != NULL ? g_path_get_basename(i->filename) : NULL;
        if (dir != NULL && g_path_is_absolute(dir) && base != NULL && *base != '\0' &&
            g_strcmp0(base, i->filename) == 0 && g_strcmp0(base, ".") != 0 &&
            g_strcmp0(base, "..") != 0 && !g_path_is_absolute(base))
            i->destination = g_build_filename(dir, base, NULL);
        g_free(base);
        g_free(dir);
        i->total_bytes = sqlite3_column_type(q, 5) == SQLITE_NULL ? -1 :
                         sqlite3_column_int64(q, 5);
        if (i->total_bytes < 0) i->total_bytes = -1;
        gint64 bytes = sqlite3_column_int64(q, 6);
        i->downloaded_bytes = bytes > 0 ? (guint64) bytes : 0;
        g_ptr_array_add(results, i);
    }
    if (rc != SQLITE_DONE) {
        sql_error(db, error, "Cannot read download history");
        g_clear_pointer(&results, g_ptr_array_unref);
    }

done:
    if (q != NULL) sqlite3_finalize(q);
    if (db != NULL) sqlite3_close(db);
    return results;
}
