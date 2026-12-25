#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sqlite3.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_manager.h"
#include "swiftget/sg_recovery.h"
#include "swiftget/sg_platform_file.h"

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
    f.dir = g_dir_make_tmp("swiftget-recovery-test-XXXXXX", &error);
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
    SgManagerOptions options = { .max_active = 1, .max_retries = 0,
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

static void
assert_file(const gchar *path, const gchar *content, gsize expected)
{
    gchar *actual = NULL;
    gsize length = 0;
    GError *error = NULL;
    g_assert_true(g_file_get_contents(path, &actual, &length, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(length, ==, expected);
    g_assert_cmpint(memcmp(actual, content, expected), ==, 0);
    g_free(actual);
}

static void
assert_range_file(Fixture *f)
{
    gchar *expected = g_malloc(131072);
    memset(expected, 'A', 65536);
    memset(expected + 65536, 'B', 65536);
    assert_file(f->output, expected, 131072);
    g_free(expected);
}

static void
test_paused_restore(void)
{
    Fixture f = fixture_new();
    start_manager(&f);
    gint64 id = enqueue(&f, "/m5/range-valid");
    (void) wait_state(&f, id, SG_DOWNLOAD_DOWNLOADING, TRUE);
    GError *error = NULL;
    g_assert_true(sg_manager_pause(f.manager, id, &error));
    g_assert_no_error(error);
    SgManagerItem before = wait_state(&f, id, SG_DOWNLOAD_PAUSED, TRUE);
    guint64 durable = before.downloaded_bytes;
    close_runtime(&f);
    open_runtime(&f);
    start_manager(&f);
    SgManagerItem after = wait_state(&f, id, SG_DOWNLOAD_PAUSED, TRUE);
    g_assert_cmpuint(after.downloaded_bytes, ==, durable);
    g_assert_cmpuint(sg_manager_active_count(f.manager), ==, 0);
    g_assert_true(sg_manager_resume(f.manager, id, &error));
    g_assert_no_error(error);
    (void) wait_state(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    assert_range_file(&f);
    fixture_free(&f);
}

static void
test_shutdown_restore(void)
{
    Fixture f = fixture_new();
    start_manager(&f);
    gint64 id = enqueue(&f, "/m6/crash-valid");
    (void) wait_state(&f, id, SG_DOWNLOAD_DOWNLOADING, TRUE);
    close_runtime(&f);
    open_runtime(&f);
    start_manager(&f);
    SgManagerItem restored;
    g_assert_true(sg_manager_get(f.manager, id, &restored));
    g_assert_cmpint(restored.status, ==, SG_DOWNLOAD_QUEUED);
    g_assert_cmpuint(restored.downloaded_bytes, >, 0);
    (void) wait_state(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    assert_range_file(&f);
    fixture_free(&f);
}

static gint64
legacy_row(Fixture *f, const gchar *endpoint)
{
    gchar *url = url_for(endpoint);
    GError *error = NULL;
    gint64 id = sg_repository_insert(f->db, url, "result.bin", f->dir, &error);
    g_assert_no_error(error);
    g_assert_cmpint(id, >, 0);
    g_assert_true(sg_repository_update_progress(f->db, id, SG_DOWNLOAD_DOWNLOADING, 100, 50, &error));
    g_assert_no_error(error);
    g_free(url);
    return id;
}

static void
test_legacy_row(void)
{
    Fixture f = fixture_new();
    gint64 id = legacy_row(&f, "/ok");
    start_manager(&f);
    SgManagerItem restored;
    g_assert_true(sg_manager_get(f.manager, id, &restored));
    g_assert_cmpint(restored.status, ==, SG_DOWNLOAD_QUEUED);
    g_assert_cmpuint(restored.downloaded_bytes, ==, 0);
    (void) wait_state(&f, id, SG_DOWNLOAD_COMPLETED, FALSE);
    assert_file(f.output, "swiftget-fixture\n", 17);
    fixture_free(&f);
}

/* Construct a realistic already-synced publication journal using existing
 * interfaces, then reopen without starting a network request. */
static gchar *
seed_proof(Fixture *f, gint64 id, SgRecoveryPhase phase, gboolean cancel)
{
    GError *error = NULL;
    SgRecovery *store = sg_recovery_open(f->db_path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(store);
    gchar *url = url_for("/missing");
    g_assert_true(sg_recovery_track(store, id, url, f->output, &error));
    g_assert_no_error(error);
    gchar *partial = g_build_filename(f->dir, ".swiftget-part-XXXXXX", NULL);
    gint fd = sg_file_create_temp(partial);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(sg_file_write(fd, "done", 4), ==, 4);
    g_assert_true(sg_file_sync(fd));
    SgFileInfo info;
    g_assert_true(sg_file_info_fd(fd, &info));
    g_assert_true(g_close(fd, &error));
    g_assert_no_error(error);
    g_assert_true(sg_recovery_sync_parent(partial, &error));
    g_assert_no_error(error);
    gchar *device = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info.device);
    gchar *inode = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info.inode);
    g_assert_true(sg_recovery_checkpoint(store, id, partial, "\"proof\"", url,
        device, inode, 4, phase == SG_RECOVERY_PUBLISH_READY ? 4 : 100,
        phase, &error));
    g_assert_no_error(error);
    if (cancel) {
        g_assert_true(sg_recovery_set_cancel_intent(store, id, &error));
        g_assert_no_error(error);
    }
    sg_recovery_close(store);
    g_free(device);
    g_free(inode);
    g_free(url);
    return partial;
}

static void
publish_case(gboolean already_published, gboolean conflict)
{
    Fixture f = fixture_new();
    gint64 id = legacy_row(&f, "/missing");
    gchar *partial = seed_proof(&f, id, SG_RECOVERY_PUBLISH_READY, FALSE);
    GError *error = NULL;
    if (already_published) {
        g_assert_true(sg_file_publish(partial, f.output));
        if (g_file_test(partial, G_FILE_TEST_EXISTS)) g_assert_cmpint(g_unlink(partial), ==, 0);
    }
    if (conflict) {
        g_assert_true(g_file_set_contents(f.output, "user", 4, &error));
        g_assert_no_error(error);
    }
    start_manager(&f);
    (void) wait_state(&f, id, conflict ? SG_DOWNLOAD_FAILED : SG_DOWNLOAD_COMPLETED, FALSE);
    assert_file(f.output, conflict ? "user" : "done", 4);
    g_assert_false(g_file_test(partial, G_FILE_TEST_EXISTS));
    g_free(partial);
    fixture_free(&f);
}

static void test_publish_ready(void) { publish_case(FALSE, FALSE); }
static void test_already_published(void) { publish_case(TRUE, FALSE); }
static void test_publication_conflict(void) { publish_case(FALSE, TRUE); }

static void
test_cancel_intent(void)
{
    Fixture f = fixture_new();
    gint64 id = legacy_row(&f, "/missing");
    gchar *partial = seed_proof(&f, id, SG_RECOVERY_PREFIX, TRUE);
    start_manager(&f);
    (void) wait_state(&f, id, SG_DOWNLOAD_CANCELLED, FALSE);
    g_assert_false(g_file_test(partial, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(f.output, G_FILE_TEST_EXISTS));
    g_free(partial);
    fixture_free(&f);
}

static void
test_single_writer_lock(void)
{
    Fixture f = fixture_new();
    GError *error = NULL;
    SgRecovery *one = sg_recovery_open(f.db_path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(one);
    SgRecovery *two = sg_recovery_open(f.db_path, &error);
    g_assert_null(two);
    g_assert_nonnull(error);
    g_clear_error(&error);
    sg_recovery_close(one);
    two = sg_recovery_open(f.db_path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(two);
    sg_recovery_close(two);
    fixture_free(&f);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_assert_nonnull(g_getenv("SWIFTGET_TEST_BASE_URL"));
    g_assert_true(sg_core_init());
    g_test_add_func("/recovery/paused-restore", test_paused_restore);
    g_test_add_func("/recovery/graceful-shutdown", test_shutdown_restore);
    g_test_add_func("/recovery/legacy-row", test_legacy_row);
    g_test_add_func("/recovery/publish-ready", test_publish_ready);
    g_test_add_func("/recovery/already-published", test_already_published);
    g_test_add_func("/recovery/publication-conflict", test_publication_conflict);
    g_test_add_func("/recovery/cancel-intent", test_cancel_intent);
    g_test_add_func("/recovery/single-writer-lock", test_single_writer_lock);
    gint result = g_test_run();
    sg_core_shutdown();
    return result;
}
