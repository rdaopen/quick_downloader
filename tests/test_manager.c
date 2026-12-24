#include <glib.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_manager.h"
#include "swiftget/sg_history.h"

typedef struct {
    gchar *dir;
    gchar *db_path;
    GMainContext *context;
    SgDatabase *database;
    SgNetwork *network;
    SgManager *manager;
    guint limit;
} Fixture;

static Fixture
setup(guint limit, guint retries)
{
    Fixture f = { .limit = limit };
    GError *error = NULL;
    f.dir = g_dir_make_tmp("swiftget-manager-test-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(f.dir);
    f.db_path = g_build_filename(f.dir, "history.db", NULL);
    f.context = g_main_context_new();
    f.database = sg_database_open(f.db_path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(f.database);
    f.network = sg_network_new(f.context, &error);
    g_assert_no_error(error);
    g_assert_nonnull(f.network);
    SgManagerOptions options = { .max_active = limit, .max_retries = retries,
                                  .timeout_ms = 8000 };
    f.manager = sg_manager_new(f.database, f.network, f.context, &options, &error);
    g_assert_no_error(error);
    g_assert_nonnull(f.manager);
    return f;
}

static void
teardown(Fixture *f)
{
    sg_manager_free(f->manager);
    g_assert_cmpuint(sg_network_active_count(f->network), ==, 0);
    sg_network_free(f->network);
    sg_database_close(f->database);
    g_main_context_unref(f->context);
    GError *error = NULL;
    GDir *dir = g_dir_open(f->dir, 0, &error);
    g_assert_no_error(error);
    const gchar *name;
    while ((name = g_dir_read_name(dir)) != NULL) {
        g_assert_false(g_str_has_prefix(name, ".swiftget-part-"));
        gchar *path = g_build_filename(f->dir, name, NULL);
        g_assert_cmpint(g_remove(path), ==, 0);
        g_free(path);
    }
    g_dir_close(dir);
    g_assert_cmpint(g_rmdir(f->dir), ==, 0);
    g_free(f->dir);
    g_free(f->db_path);
}

static gint64
enqueue(Fixture *f, const gchar *endpoint, const gchar *name)
{
    gchar *url = g_strconcat(g_getenv("SWIFTGET_TEST_BASE_URL"), endpoint, NULL);
    gchar *path = g_build_filename(f->dir, name, NULL);
    GError *error = NULL;
    gint64 id = sg_manager_enqueue(f->manager, url, path, &error);
    g_assert_no_error(error);
    g_assert_cmpint(id, >, 0);
    g_free(path);
    g_free(url);
    return id;
}

static SgManagerItem
snapshot(Fixture *f, gint64 id)
{
    SgManagerItem item;
    g_assert_true(sg_manager_get(f->manager, id, &item));
    return item;
}

static void
drive(Fixture *f)
{
    (void) g_main_context_iteration(f->context, FALSE);
    g_assert_null(sg_manager_fault(f->manager));
    g_assert_cmpuint(sg_manager_active_count(f->manager), <=, f->limit);
    g_usleep(1000);
}

static SgManagerItem
wait_for(Fixture *f, gint64 id, gint status, gboolean require_bytes)
{
    gint64 deadline = g_get_monotonic_time() + 12 * G_USEC_PER_SEC;
    SgManagerItem item = snapshot(f, id);
    while (g_get_monotonic_time() < deadline) {
        item = snapshot(f, id);
        if (item.status == status && (!require_bytes || item.downloaded_bytes > 0)) return item;
        if (sg_manager_is_terminal(item.status) && item.status != status) break;
        drive(f);
    }
    g_test_message("id=%" G_GINT64_FORMAT " current=%d wanted=%d message=%s",
                   id, item.status, status, item.message);
    g_assert_cmpint(item.status, ==, status);
    if (require_bytes) g_assert_cmpuint(item.downloaded_bytes, >, 0);
    return item;
}

static void
assert_file(Fixture *f, const gchar *name, const gchar *expected, gsize length)
{
    gchar *path = g_build_filename(f->dir, name, NULL);
    gchar *actual = NULL;
    gsize size = 0;
    GError *error = NULL;
    g_assert_true(g_file_get_contents(path, &actual, &size, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(size, ==, length);
    g_assert_cmpint(memcmp(actual, expected, length), ==, 0);
    g_free(actual);
    g_free(path);
}

static void
assert_absent(Fixture *f, const gchar *name)
{
    gchar *path = g_build_filename(f->dir, name, NULL);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_free(path);
}

static void
test_queue_limit(void)
{
    Fixture f = setup(1, 0);
    gint64 a = enqueue(&f, "/drip", "a");
    gint64 b = enqueue(&f, "/ok", "b");
    (void) wait_for(&f, a, SG_DOWNLOAD_DOWNLOADING, TRUE);
    g_assert_cmpuint(sg_manager_active_count(f.manager), ==, 1);
    g_assert_cmpint(snapshot(&f, b).status, ==, SG_DOWNLOAD_QUEUED);
    (void) wait_for(&f, a, SG_DOWNLOAD_COMPLETED, FALSE);
    (void) wait_for(&f, b, SG_DOWNLOAD_COMPLETED, FALSE);
    assert_file(&f, "a", "firstfinal", 10);
    assert_file(&f, "b", "swiftget-fixture\n", 17);
    teardown(&f);
}

static void
test_parallel(void)
{
    Fixture f = setup(2, 0);
    gint64 a = enqueue(&f, "/pair", "a");
    gint64 b = enqueue(&f, "/pair", "b");
    (void) wait_for(&f, a, SG_DOWNLOAD_COMPLETED, FALSE);
    (void) wait_for(&f, b, SG_DOWNLOAD_COMPLETED, FALSE);
    assert_file(&f, "a", "parallel-ok\n", 12);
    assert_file(&f, "b", "parallel-ok\n", 12);
    teardown(&f);
}

static void
test_queued_pause(void)
{
    Fixture f = setup(1, 0);
    gint64 a = enqueue(&f, "/ok", "a");
    gint64 b = enqueue(&f, "/ok", "b");
    GError *error = NULL;
    g_assert_true(sg_manager_pause(f.manager, a, &error));
    g_assert_no_error(error);
    (void) wait_for(&f, b, SG_DOWNLOAD_COMPLETED, FALSE);
    g_assert_cmpint(snapshot(&f, a).status, ==, SG_DOWNLOAD_PAUSED);
    g_assert_true(sg_manager_resume(f.manager, a, &error));
    g_assert_no_error(error);
    (void) wait_for(&f, a, SG_DOWNLOAD_COMPLETED, FALSE);
    teardown(&f);
}

static void
range_test(const gchar *endpoint, gboolean retained, gboolean changed)
{
    Fixture f = setup(1, 0);
    gint64 a = enqueue(&f, endpoint, "file");
    (void) wait_for(&f, a, SG_DOWNLOAD_DOWNLOADING, TRUE);
    GError *error = NULL;
    g_assert_true(sg_manager_pause(f.manager, a, &error));
    g_assert_no_error(error);
    SgManagerItem paused = wait_for(&f, a, SG_DOWNLOAD_PAUSED, FALSE);
    g_assert_cmpuint(sg_manager_active_count(f.manager), ==, 0);
    assert_absent(&f, "file");
    if (retained) {
        g_assert_cmpuint(paused.downloaded_bytes, >, 0);
        g_assert_cmpuint(paused.downloaded_bytes, <=, 65536);
        g_assert_cmpint(paused.total_bytes, ==, 131072);
    } else {
        g_assert_cmpuint(paused.downloaded_bytes, ==, 0);
    }
    g_assert_true(sg_manager_resume(f.manager, a, &error));
    g_assert_no_error(error);
    (void) wait_for(&f, a, SG_DOWNLOAD_COMPLETED, FALSE);
    gchar *body = g_malloc(131072);
    if (changed) memset(body, 'C', 131072);
    else { memset(body, 'A', 65536); memset(body + 65536, 'B', 65536); }
    assert_file(&f, "file", body, 131072);
    g_free(body);
    teardown(&f);
}

static void test_resume(void) {
#ifdef G_OS_WIN32
    g_test_skip("Windows uses fresh restart in M5");
#else
    range_test("/m5/range-valid", TRUE, FALSE);
#endif
}
static void test_changed(void) {
#ifdef G_OS_WIN32
    g_test_skip("Windows uses fresh restart in M5");
#else
    range_test("/m5/range-changed", TRUE, TRUE);
#endif
}
static void test_ignored(void) {
#ifdef G_OS_WIN32
    g_test_skip("Windows uses fresh restart in M5");
#else
    range_test("/m5/range-ignored", TRUE, FALSE);
#endif
}
static void test_bad_range(void) {
#ifdef G_OS_WIN32
    g_test_skip("Windows uses fresh restart in M5");
#else
    range_test("/m5/range-bad", TRUE, FALSE);
#endif
}
static void test_no_etag(void) { range_test("/m5/range-no-etag", FALSE, FALSE); }

static void
test_cancel_queued(void)
{
    Fixture f = setup(1, 0);
    gint64 id = enqueue(&f, "/ok", "file");
    GError *error = NULL;
    g_assert_true(sg_manager_cancel(f.manager, id, &error));
    g_assert_no_error(error);
    g_assert_cmpint(snapshot(&f, id).status, ==, SG_DOWNLOAD_CANCELLED);
    assert_absent(&f, "file");
    teardown(&f);
}

static void
test_cancel_paused(void)
{
    Fixture f = setup(1, 0);
    gint64 id = enqueue(&f, "/m5/range-cancel", "file");
    (void) wait_for(&f, id, SG_DOWNLOAD_DOWNLOADING, TRUE);
    GError *error = NULL;
    g_assert_true(sg_manager_pause(f.manager, id, &error));
    g_assert_no_error(error);
    (void) wait_for(&f, id, SG_DOWNLOAD_PAUSED, FALSE);
    g_assert_true(sg_manager_cancel(f.manager, id, &error));
    g_assert_no_error(error);
    g_assert_cmpint(snapshot(&f, id).status, ==, SG_DOWNLOAD_CANCELLED);
    assert_absent(&f, "file");
    teardown(&f);
}

static void
test_duplicate_destination(void)
{
    Fixture f = setup(1, 0);
    (void) enqueue(&f, "/ok", "file");
    gchar *url = g_strconcat(g_getenv("SWIFTGET_TEST_BASE_URL"), "/ok", NULL);
    gchar *path = g_build_filename(f.dir, "file", NULL);
    GError *error = NULL;
    g_assert_cmpint(sg_manager_enqueue(f.manager, url, path, &error), ==, 0);
    g_assert_nonnull(error);
    g_clear_error(&error);
    g_free(url);
    g_free(path);
    teardown(&f);
}

static void
test_cancel_active(void)
{
    Fixture f = setup(1, 0);
    gint64 id = enqueue(&f, "/drip", "file");
    (void) wait_for(&f, id, SG_DOWNLOAD_DOWNLOADING, TRUE);
    GError *error = NULL;
    g_assert_true(sg_manager_cancel(f.manager, id, &error));
    g_assert_no_error(error);
    (void) wait_for(&f, id, SG_DOWNLOAD_CANCELLED, FALSE);
    g_assert_cmpuint(sg_manager_active_count(f.manager), ==, 0);
    assert_absent(&f, "file");
    teardown(&f);
}

static void
test_retry(void)
{
    Fixture f = setup(1, 2);
    gint64 id = enqueue(&f, "/m5/retry", "file");
    SgManagerItem item = wait_for(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    g_assert_cmpuint(item.retries, ==, 1);
    assert_file(&f, "file", "swiftget-fixture\n", 17);
    teardown(&f);
}

static void
test_retry_exhausted(void)
{
    Fixture f = setup(1, 1);
    gint64 id = enqueue(&f, "/m5/retry-exhausted", "file");
    SgManagerItem item = wait_for(&f, id, SG_DOWNLOAD_FAILED, FALSE);
    g_assert_cmpuint(item.retries, ==, 1);
    assert_absent(&f, "file");
    teardown(&f);
}

static void
test_manual_retry(void)
{
    Fixture f = setup(1, 0);
    gint64 id = enqueue(&f, "/m5/manual-retry", "file");
    (void) wait_for(&f, id, SG_DOWNLOAD_FAILED, FALSE);
    GError *error = NULL;
    g_assert_true(sg_manager_retry(f.manager, id, &error));
    g_assert_no_error(error);
    (void) wait_for(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    assert_file(&f, "file", "swiftget-fixture\n", 17);
    teardown(&f);
}

static void
test_permanent_failure(void)
{
    Fixture f = setup(1, 2);
    gint64 id = enqueue(&f, "/missing", "file");
    SgManagerItem item = wait_for(&f, id, SG_DOWNLOAD_FAILED, FALSE);
    g_assert_cmpuint(item.retries, ==, 0);
    assert_absent(&f, "file");
    teardown(&f);
}

static void
test_persistence(void)
{
    Fixture f = setup(1, 0);
    gint64 id = enqueue(&f, "/ok", "file");
    (void) wait_for(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    sqlite3 *db = NULL;
    g_assert_cmpint(sqlite3_open_v2(f.db_path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
    sqlite3_stmt *query = NULL;
    g_assert_cmpint(sqlite3_prepare_v2(db,
        "SELECT status, downloaded_bytes, total_bytes FROM downloads WHERE id=?1",
        -1, &query, NULL), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_bind_int64(query, 1, id), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_step(query), ==, SQLITE_ROW);
    g_assert_cmpint(sqlite3_column_int(query, 0), ==, SG_DOWNLOAD_COMPLETED);
    g_assert_cmpint(sqlite3_column_int64(query, 1), ==, 17);
    g_assert_cmpint(sqlite3_column_int64(query, 2), ==, 17);
    g_assert_cmpint(sqlite3_step(query), ==, SQLITE_DONE);
    sqlite3_finalize(query);
    sqlite3_close(db);
    teardown(&f);
}

static void
test_remove_record(void)
{
    Fixture f = setup(1, 0);
    gint64 id = enqueue(&f, "/ok", "keep.bin");
    GError *error = NULL;
    g_assert_false(sg_manager_remove(f.manager, id, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);
    (void) wait_for(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    g_assert_true(sg_manager_remove(f.manager, id, &error));
    g_assert_no_error(error);
    SgManagerItem item;
    g_assert_false(sg_manager_get(f.manager, id, &item));
    GPtrArray *history = sg_history_page(f.db_path, 0, 10, &error);
    g_assert_no_error(error);
    g_assert_nonnull(history);
    g_assert_cmpuint(history->len, ==, 0);
    g_ptr_array_unref(history);
    gchar *path = g_build_filename(f.dir, "keep.bin", NULL);
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
    g_free(path);
    teardown(&f);
}

static void
count_event(const SgManagerItem *item, gpointer data)
{
    guint *count = data;
    g_assert_cmpint(item->id, >, 0);
    (*count)++;
}

static void
test_event_listener(void)
{
    Fixture f = setup(1, 0);
    guint count = 0;
    sg_manager_set_event_callback(f.manager, count_event, &count);
    gint64 id = enqueue(&f, "/ok", "listener.bin");
    g_assert_cmpuint(count, ==, 1);
    GError *error = NULL;
    g_assert_true(sg_manager_pause(f.manager, id, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(count, ==, 2);
    sg_manager_set_event_callback(f.manager, NULL, NULL);
    g_assert_true(sg_manager_resume(f.manager, id, &error));
    g_assert_no_error(error);
    (void) wait_for(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    g_assert_cmpuint(count, ==, 2);
    teardown(&f);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_assert_nonnull(g_getenv("SWIFTGET_TEST_BASE_URL"));
    g_assert_true(sg_core_init());
    g_test_add_func("/manager/queue-limit", test_queue_limit);
    g_test_add_func("/manager/parallel", test_parallel);
    g_test_add_func("/manager/queued-pause", test_queued_pause);
    g_test_add_func("/manager/resume", test_resume);
    g_test_add_func("/manager/changed-resource", test_changed);
    g_test_add_func("/manager/ignored-range", test_ignored);
    g_test_add_func("/manager/bad-range", test_bad_range);
    g_test_add_func("/manager/no-etag", test_no_etag);
    g_test_add_func("/manager/cancel-queued", test_cancel_queued);
    g_test_add_func("/manager/cancel-paused", test_cancel_paused);
    g_test_add_func("/manager/duplicate-destination", test_duplicate_destination);
    g_test_add_func("/manager/cancel-active", test_cancel_active);
    g_test_add_func("/manager/retry", test_retry);
    g_test_add_func("/manager/retry-exhausted", test_retry_exhausted);
    g_test_add_func("/manager/manual-retry", test_manual_retry);
    g_test_add_func("/manager/permanent-failure", test_permanent_failure);
    g_test_add_func("/manager/persistence", test_persistence);
    g_test_add_func("/manager/remove-record", test_remove_record);
    g_test_add_func("/manager/event-listener", test_event_listener);
    int result = g_test_run();
    sg_core_shutdown();
    return result;
}
