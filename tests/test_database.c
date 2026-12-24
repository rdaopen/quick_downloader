
#include <glib.h>
#include <glib/gstdio.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_database.h"
#include "swiftget/sg_repository.h"

static SgDatabase *
open_memory_database(void)
{
    GError *error = NULL;

    SgDatabase *database = sg_database_open(
        ":memory:",
        &error
    );

    g_assert_no_error(error);
    g_assert_nonnull(database);

    return database;
}

static gint64
insert_download(SgDatabase *database)
{
    GError *error = NULL;

    gint64 id = sg_repository_insert(
        database,
        "https://example.com/archive.zip",
        "archive.zip",
        "/tmp",
        &error
    );

    g_assert_no_error(error);
    g_assert_cmpint(id, >, 0);

    return id;
}

static void
test_schema(void)
{
    SgDatabase *database = open_memory_database();
    GError *error = NULL;

    gint version = sg_database_get_schema_version(
        database,
        &error
    );

    g_assert_no_error(error);
    g_assert_cmpint(version, ==, 1);

    sg_database_close(database);
}

static void
test_insert_and_get(void)
{
    SgDatabase *database = open_memory_database();
    gint64 id = insert_download(database);

    GError *error = NULL;

    SgDownload *download = sg_repository_get(
        database, id, &error
    );

    g_assert_no_error(error);
    g_assert_nonnull(download);

    g_assert_cmpint(download->id, ==, id);

    g_assert_cmpstr(
        download->filename,
        ==,
        "archive.zip"
    );

    g_assert_cmpint(
        download->status,
        ==,
        SG_DOWNLOAD_QUEUED
    );

    g_assert_cmpint(download->total_bytes, ==, -1);
    g_assert_cmpint(download->downloaded_bytes, ==, 0);

    sg_download_free(download);
    sg_database_close(database);
}

static void
test_list(void)
{
    SgDatabase *database = open_memory_database();

    insert_download(database);
    insert_download(database);

    GError *error = NULL;

    GPtrArray *downloads = sg_repository_list(
        database, &error
    );

    g_assert_no_error(error);
    g_assert_nonnull(downloads);
    g_assert_cmpuint(downloads->len, ==, 2);

    g_ptr_array_unref(downloads);
    sg_database_close(database);
}

static void
test_update_progress(void)
{
    SgDatabase *database = open_memory_database();
    gint64 id = insert_download(database);

    GError *error = NULL;

    gboolean result = sg_repository_update_progress(
        database,
        id,
        SG_DOWNLOAD_DOWNLOADING,
        10000,
        2500,
        &error
    );

    g_assert_no_error(error);
    g_assert_true(result);

    SgDownload *download = sg_repository_get(
        database, id, &error
    );

    g_assert_no_error(error);
    g_assert_nonnull(download);

    g_assert_cmpint(download->total_bytes, ==, 10000);
    g_assert_cmpint(download->downloaded_bytes, ==, 2500);

    g_assert_cmpint(
        download->status,
        ==,
        SG_DOWNLOAD_DOWNLOADING
    );

    sg_download_free(download);
    sg_database_close(database);
}

static void
test_delete(void)
{
    SgDatabase *database = open_memory_database();
    gint64 id = insert_download(database);

    GError *error = NULL;

    g_assert_true(
        sg_repository_delete(database, id, &error)
    );

    g_assert_no_error(error);

    SgDownload *download = sg_repository_get(
        database, id, &error
    );

    g_assert_null(download);

    g_assert_error(
        error,
        SG_DATABASE_ERROR,
        SG_DATABASE_ERROR_NOT_FOUND
    );

    g_clear_error(&error);
    sg_database_close(database);
}

static void
test_invalid_progress(void)
{
    SgDatabase *database = open_memory_database();
    gint64 id = insert_download(database);

    GError *error = NULL;

    gboolean result = sg_repository_update_progress(
        database,
        id,
        SG_DOWNLOAD_DOWNLOADING,
        1000,
        2000,
        &error
    );

    g_assert_false(result);

    g_assert_error(
        error,
        SG_DATABASE_ERROR,
        SG_DATABASE_ERROR_INVALID_ARGUMENT
    );

    g_clear_error(&error);
    sg_database_close(database);
}

static void
test_persistence(void)
{
    GError *error = NULL;

    gchar *directory = g_dir_make_tmp(
        "swiftget-test-XXXXXX",
        &error
    );

    g_assert_no_error(error);
    g_assert_nonnull(directory);

    gchar *path = g_build_filename(
        directory,
        "test.db",
        NULL
    );

    SgDatabase *database = sg_database_open(
        path, &error
    );

    g_assert_no_error(error);
    g_assert_nonnull(database);

    gint64 id = insert_download(database);

    g_assert_true(
        sg_repository_update_progress(
            database,
            id,
            SG_DOWNLOAD_PAUSED,
            10000,
            5000,
            &error
        )
    );

    g_assert_no_error(error);

    sg_database_close(database);

    database = sg_database_open(path, &error);

    g_assert_no_error(error);
    g_assert_nonnull(database);

    SgDownload *download = sg_repository_get(
        database, id, &error
    );

    g_assert_no_error(error);
    g_assert_nonnull(download);

    g_assert_cmpint(download->downloaded_bytes, ==, 5000);

    g_assert_cmpint(
        download->status,
        ==,
        SG_DOWNLOAD_PAUSED
    );

    sg_download_free(download);
    sg_database_close(database);

    gchar *wal = g_strconcat(path, "-wal", NULL);
    gchar *shm = g_strconcat(path, "-shm", NULL);

    g_remove(wal);
    g_remove(shm);
    g_remove(path);
    g_rmdir(directory);

    g_free(wal);
    g_free(shm);
    g_free(path);
    g_free(directory);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    if (!sg_core_init()) {
        return 1;
    }

    g_test_add_func(
        "/database/schema",
        test_schema
    );

    g_test_add_func(
        "/database/insert-get",
        test_insert_and_get
    );

    g_test_add_func(
        "/database/list",
        test_list
    );

    g_test_add_func(
        "/database/update-progress",
        test_update_progress
    );

    g_test_add_func(
        "/database/delete",
        test_delete
    );

    g_test_add_func(
        "/database/invalid-progress",
        test_invalid_progress
    );

    g_test_add_func(
        "/database/persistence",
        test_persistence
    );

    int result = g_test_run();

    sg_core_shutdown();

    return result;
}
