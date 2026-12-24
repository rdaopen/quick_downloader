#include <glib.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include "swiftget/sg_database.h"
#include "swiftget/sg_repository.h"
#include "swiftget/sg_history.h"

static void
cleanup(const gchar *dir, const gchar *path)
{
    GDir *contents = g_dir_open(dir, 0, NULL);
    const gchar *name;
    while (contents != NULL && (name = g_dir_read_name(contents)) != NULL) {
        gchar *file = g_build_filename(dir, name, NULL);
        g_remove(file);
        g_free(file);
    }
    if (contents != NULL) g_dir_close(contents);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_repository_history(void)
{
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("swiftget-history-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = g_build_filename(dir, "history.db", NULL);
    SgDatabase *db = sg_database_open(path, &error);
    g_assert_nonnull(db);
    g_assert_no_error(error);
    gint64 ids[3];
    for (guint n = 0; n < 3; n++) {
        gchar *filename = g_strdup_printf("file-%u.bin", n);
        ids[n] = sg_repository_insert(db, "https://example.org/file", filename, dir, &error);
        g_assert_no_error(error);
        g_assert_cmpint(ids[n], >, 0);
        g_assert_true(sg_repository_update_progress(db, ids[n], SG_DOWNLOAD_COMPLETED, 100, 100, &error));
        g_assert_no_error(error);
        g_free(filename);
    }
    GPtrArray *first = sg_history_page(path, 0, 2, &error);
    g_assert_no_error(error);
    g_assert_nonnull(first);
    g_assert_cmpuint(first->len, ==, 2);
    SgHistoryItem *newest = g_ptr_array_index(first, 0);
    g_assert_cmpint(newest->id, ==, ids[2]);
    g_assert_cmpint(newest->status, ==, SG_DOWNLOAD_COMPLETED);
    g_assert_cmpuint(newest->downloaded_bytes, ==, 100);
    gchar *expected = g_build_filename(dir, "file-2.bin", NULL);
    g_assert_cmpstr(newest->destination, ==, expected);
    g_free(expected);
    SgHistoryItem *second = g_ptr_array_index(first, 1);
    GPtrArray *next = sg_history_page(path, second->id, 2, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(next->len, ==, 1);
    SgHistoryItem *oldest = g_ptr_array_index(next, 0);
    g_assert_cmpint(oldest->id, ==, ids[0]);
    GPtrArray *last = sg_history_page(path, oldest->id, 2, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(last->len, ==, 0);
    g_ptr_array_unref(first);
    g_ptr_array_unref(next);
    g_ptr_array_unref(last);
    sg_database_close(db);
    cleanup(dir, path);
    g_free(path);
    g_free(dir);
}

static void
test_invalid_legacy(void)
{
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("swiftget-history-legacy-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = g_build_filename(dir, "history.db", NULL);
    sqlite3 *db = NULL;
    g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_exec(db,
        "CREATE TABLE downloads (id INTEGER PRIMARY KEY,status INTEGER,url TEXT,"
        "filename TEXT,save_dir TEXT,total_bytes INTEGER,downloaded_bytes INTEGER);"
        "INSERT INTO downloads VALUES(1,0,'http://localhost/','../invalid','relative',NULL,-5);",
        NULL, NULL, NULL), ==, SQLITE_OK);
    sqlite3_close(db);
    GPtrArray *rows = sg_history_page(path, 0, 10, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);
    SgHistoryItem *i = g_ptr_array_index(rows, 0);
    g_assert_null(i->destination);
    g_assert_cmpint(i->total_bytes, ==, -1);
    g_assert_cmpuint(i->downloaded_bytes, ==, 0);
    g_ptr_array_unref(rows);
    cleanup(dir, path);
    g_free(path);
    g_free(dir);
}

static void
test_read_only_open(void)
{
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("swiftget-history-missing-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = g_build_filename(dir, "missing.db", NULL);
    g_assert_null(sg_history_page(path, 0, 10, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_assert_null(sg_history_page(path, 0, 0, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    cleanup(dir, path);
    g_free(path);
    g_free(dir);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/history/repository-pagination", test_repository_history);
    g_test_add_func("/history/invalid-legacy", test_invalid_legacy);
    g_test_add_func("/history/read-only", test_read_only_open);
    return g_test_run();
}
