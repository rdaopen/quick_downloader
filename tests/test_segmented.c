#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <glib.h>
#include <glib/gstdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string.h>
#include <sqlite3.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_manager.h"
#include "swiftget/sg_recovery.h"
#include "swiftget/sg_segment_plan.h"

typedef struct {
    gchar *dir;
    gchar *db_path;
    gchar *output;
    GMainContext *context;
    SgDatabase *db;
    SgNetwork *network;
    SgManager *manager;
} Fixture;

static void
open_runtime(Fixture *f)
{
    GError *error = NULL;
    f->db = sg_database_open(f->db_path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(f->db);
    f->context = g_main_context_new();
    f->network = sg_network_new(f->context, &error);
    g_assert_no_error(error);
    g_assert_nonnull(f->network);
}

static Fixture
fixture_new(void)
{
    Fixture f = {0};
    GError *error = NULL;
    f.dir = g_dir_make_tmp("swiftget-segment-test-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(f.dir);
    f.db_path = g_build_filename(f.dir, "history.db", NULL);
    f.output = g_build_filename(f.dir, "result.bin", NULL);
    open_runtime(&f);
    return f;
}

static void
start_manager(Fixture *f)
{
    GError *error = NULL;
    SgManagerOptions options = { .max_active = 1, .max_retries = 1, .max_segments = 4,
        .timeout_ms = 10000, .recovery_path = f->db_path };
    f->manager = sg_manager_new(f->db, f->network, f->context, &options, &error);
    g_assert_no_error(error);
    g_assert_nonnull(f->manager);
}

static void
close_runtime(Fixture *f)
{
    sg_manager_free(f->manager);
    f->manager = NULL;
    g_assert_cmpuint(sg_network_active_count(f->network), ==, 0);
    sg_network_free(f->network);
    sg_database_close(f->db);
    g_main_context_unref(f->context);
    f->network = NULL;
    f->db = NULL;
    f->context = NULL;
}

static void
fixture_free(Fixture *f)
{
    if (f->db != NULL) close_runtime(f);
    GError *error = NULL;
    GDir *dir = g_dir_open(f->dir, 0, &error);
    g_assert_no_error(error);
    const gchar *name;
    while ((name = g_dir_read_name(dir)) != NULL) {
        /* In these cases every owned partial should have been retired. */
        g_assert_false(g_str_has_prefix(name, ".swiftget-part-"));
        gchar *path = g_build_filename(f->dir, name, NULL);
        g_assert_cmpint(g_remove(path), ==, 0);
        g_free(path);
    }
    g_dir_close(dir);
    g_assert_cmpint(g_rmdir(f->dir), ==, 0);
    g_free(f->dir);
    g_free(f->output);
    g_free(f->db_path);
}

static gchar *
url_for(const gchar *endpoint)
{
    return g_strconcat(g_getenv("SWIFTGET_TEST_BASE_URL"), endpoint, NULL);
}

static gint64
enqueue(Fixture *f, const gchar *endpoint)
{
    gchar *url = url_for(endpoint);
    GError *error = NULL;
    gint64 id = sg_manager_enqueue(f->manager, url, f->output, &error);
    g_assert_no_error(error);
    g_assert_cmpint(id, >, 0);
    g_free(url);
    return id;
}

static SgManagerItem
wait_state(Fixture *f, gint64 id, gint state, gboolean bytes)
{
    gint64 deadline = g_get_monotonic_time() + 12 * G_USEC_PER_SEC;
    SgManagerItem item;
    do {
        g_assert_null(sg_manager_fault(f->manager));
        g_assert_true(sg_manager_get(f->manager, id, &item));
        if (item.status == state && (!bytes || item.downloaded_bytes > 0)) return item;
        if (sg_manager_is_terminal(item.status) && item.status != state) break;
        (void) g_main_context_iteration(f->context, FALSE);
        g_usleep(1000);
    } while (g_get_monotonic_time() < deadline);
    g_test_message("state=%d wanted=%d message=%s", item.status, state, item.message);
    g_assert_cmpint(item.status, ==, state);
    if (bytes) g_assert_cmpuint(item.downloaded_bytes, >, 0);
    return item;
}

#define M7_SIZE ((gsize) (8 * 1024 * 1024 + 37))
#define HASH_ORIGINAL "b81e0d9a408033cc553a4db331a6e75a6b1e0ce705465bc741929329b2620512"
#define HASH_CHANGED "ed6a4944406c497b928005c62d0995b59845cffee9eccacd013d20256b8c6942"

static void
assert_output(Fixture *f, const gchar *expected)
{
    gchar *data = NULL;
    gsize size = 0;
    GError *error = NULL;
    g_assert_true(g_file_get_contents(f->output, &data, &size, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(size, ==, M7_SIZE);
    gchar *digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                 (const guchar *) data, size);
    g_assert_cmpstr(digest, ==, expected);
    g_free(digest);
    g_free(data);
    sqlite3 *db = NULL;
    g_assert_cmpint(sqlite3_open(f->db_path, &db), ==, SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    g_assert_cmpint(sqlite3_prepare_v2(db,
        "SELECT (SELECT count(*) FROM swiftget_recovery_v1),"
        "(SELECT count(*) FROM swiftget_segment_sets_v1)", -1, &stmt, NULL), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
    g_assert_cmpint(sqlite3_column_int(stmt, 0), ==, 0);
    g_assert_cmpint(sqlite3_column_int(stmt, 1), ==, 0);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

static void
test_plan(void)
{
    SgSegmentRange ranges[SG_SEGMENTS_MAX];
    const gint64 totals[] = { 8, (gint64) M7_SIZE, G_MAXINT64 };
    for (guint i = 0; i < G_N_ELEMENTS(totals); i++) {
        for (guint n = 2; n <= SG_SEGMENTS_MAX; n++) {
            gint64 next = 0;
            g_assert_true(sg_segment_plan(totals[i], n, ranges));
            for (guint j = 0; j < n; j++) {
                g_assert_cmpint(ranges[j].start, ==, next);
                g_assert_cmpint(ranges[j].end, >=, next);
                next = ranges[j].end + 1;
            }
            g_assert_cmpint(next, ==, totals[i]);
            g_assert_cmpuint(sg_segment_mask_bytes(totals[i], n, (1U << n) - 1U),
                             ==, (guint64) totals[i]);
        }
    }
    g_assert_false(sg_segment_plan(3, 4, ranges));
    g_assert_cmpuint(sg_segment_choose_count(M7_SIZE, 4, SG_SEGMENT_DEFAULT_THRESHOLD), ==, 4);
    g_assert_cmpuint(sg_segment_choose_count(1234, 4, SG_SEGMENT_DEFAULT_THRESHOLD), ==, 0);
}

static void
test_parse(void)
{
    SgSegmentRange r;
    gint64 total;
    g_assert_true(sg_segment_parse_range("bytes 0-0/123", &r, &total));
    g_assert_cmpint(r.start, ==, 0);
    g_assert_cmpint(r.end, ==, 0);
    g_assert_cmpint(total, ==, 123);
    const gchar *bad[] = { "", "bytes 0-1/*", "bytes 2-1/3", "bytes 0-3/3",
                           "bytes 0-1/9223372036854775808", "bytes 0-0/1x",
                           "bytes 0-0/0", "bytes -1-2/4" };
    for (guint i = 0; i < G_N_ELEMENTS(bad); i++)
        g_assert_false(sg_segment_parse_range(bad[i], &r, &total));
    r = (SgSegmentRange) { 0, 0 };
    SgNetworkResponse response = { .http_status = 206, .content_length = 1,
        .identity_encoding = TRUE, .has_content_range = TRUE, .etag = "\"v1\"",
        .content_range = "bytes 0-0/123", .effective_url = "http://localhost/file" };
    g_assert_true(sg_segment_matches(&response, r, 123, "\"v1\"", response.effective_url));
    response.http_status = 200;
    g_assert_false(sg_segment_matches(&response, r, 123, "\"v1\"", response.effective_url));
    response.http_status = 206;
    g_assert_false(sg_segment_matches(&response, r, 123, "\"v2\"", response.effective_url));
}

static void
test_success(gconstpointer data)
{
    const gchar *name = data;
    Fixture f = fixture_new();
    start_manager(&f);
    gchar *endpoint = g_strconcat("/m7/", name, NULL);
    gint64 id = enqueue(&f, endpoint);
    g_free(endpoint);
    SgManagerItem item = wait_state(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    gboolean segmented = strcmp(name, "parallel") == 0 || strcmp(name, "retry") == 0;
    g_assert_cmpuint(item.segments_total, ==, segmented ? 4U : 0U);
    g_assert_cmpuint(item.segments_completed, ==, segmented ? 4U : 0U);
    g_assert_cmpuint(item.segment_retries, ==, strcmp(name, "retry") == 0 ? 1U : 0U);
    g_assert_cmpuint(item.downloaded_bytes, ==, M7_SIZE);
    assert_output(&f, strcmp(name, "changed") == 0 ? HASH_CHANGED : HASH_ORIGINAL);
    fixture_free(&f);
}

static void
wait_segment(Fixture *f, gint64 id)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    do {
        SgManagerItem item;
        g_assert_null(sg_manager_fault(f->manager));
        g_assert_true(sg_manager_get(f->manager, id, &item));
        if (item.status == SG_DOWNLOAD_DOWNLOADING && item.segments_completed > 0) {
            g_assert_cmpuint(item.segments_completed, <, 4);
            return;
        }
        g_assert_false(sg_manager_is_terminal(item.status));
        (void) g_main_context_iteration(f->context, FALSE);
        g_usleep(1000);
    } while (g_get_monotonic_time() < deadline);
    g_test_message("Timed out waiting for a durable segment");
    g_assert_true(FALSE);
}

static void
test_pause_restore(void)
{
    Fixture f = fixture_new();
    start_manager(&f);
    gint64 id = enqueue(&f, "/m7/pause");
    wait_segment(&f, id);
    GError *error = NULL;
    g_assert_true(sg_manager_pause(f.manager, id, &error));
    g_assert_no_error(error);
    SgManagerItem before = wait_state(&f, id, SG_DOWNLOAD_PAUSED, TRUE);
    g_assert_cmpuint(before.segments_completed, ==, 1);
    g_assert_cmpuint(before.downloaded_bytes, ==, (M7_SIZE + 3) / 4);
    close_runtime(&f);
    open_runtime(&f);
    start_manager(&f);
    SgManagerItem after = wait_state(&f, id, SG_DOWNLOAD_PAUSED, TRUE);
    g_assert_cmpuint(after.segments_completed, ==, before.segments_completed);
    g_assert_cmpuint(after.downloaded_bytes, ==, before.downloaded_bytes);
    g_assert_true(sg_manager_resume(f.manager, id, &error));
    g_assert_no_error(error);
    SgManagerItem done = wait_state(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    g_assert_cmpuint(done.segments_completed, ==, 4);
    assert_output(&f, HASH_ORIGINAL);
    fixture_free(&f);
}

static void
test_cancel(void)
{
    Fixture f = fixture_new();
    start_manager(&f);
    gint64 id = enqueue(&f, "/m7/cancel");
    wait_segment(&f, id);
    GError *error = NULL;
    g_assert_true(sg_manager_cancel(f.manager, id, &error));
    g_assert_no_error(error);
    (void) wait_state(&f, id, SG_DOWNLOAD_CANCELLED, FALSE);
    g_assert_false(g_file_test(f.output, G_FILE_TEST_EXISTS));
    fixture_free(&f);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_assert_nonnull(g_getenv("SWIFTGET_TEST_BASE_URL"));
    g_assert_true(sg_core_init());
    g_test_add_func("/segments/plan", test_plan);
    g_test_add_func("/segments/parse", test_parse);
    g_test_add_data_func("/segments/parallel", "parallel", test_success);
    g_test_add_data_func("/segments/retry", "retry", test_success);
    g_test_add_data_func("/segments/ignore-probe", "ignore-probe", test_success);
    g_test_add_data_func("/segments/no-etag", "no-etag", test_success);
    g_test_add_data_func("/segments/changed", "changed", test_success);
    g_test_add_data_func("/segments/ignore-range", "ignore-range", test_success);
    g_test_add_data_func("/segments/bad-range", "bad-range", test_success);
    g_test_add_func("/segments/pause-restore", test_pause_restore);
    g_test_add_func("/segments/cancel", test_cancel);
    gint result = g_test_run();
    sg_core_shutdown();
    return result;
}
