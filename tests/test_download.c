#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_network.h"
#include "swiftget/sg_download_job.h"

#define LARGE_SIZE (4U * 1024U * 1024U)
#define BUFFER_LIMIT (2U * 1024U * 1024U)

typedef struct {
    GMainLoop *loop;
    gboolean finished;
    gboolean success;
    guint64 bytes;
    gint64 total;
    gsize peak;
    guint64 pauses;
    guint64 last_progress;
    gchar *message;
    const gchar *race_destination; /* optional test-only collision */
    gboolean created_race;
} TestState;

static void
on_progress(const SgJobProgress *progress, gpointer data)
{
    TestState *state = data;
    g_assert_cmpuint(progress->written_bytes, >=, state->last_progress);
    g_assert_cmpuint(progress->buffered_bytes, <=, BUFFER_LIMIT);
    state->last_progress = progress->written_bytes;
    if (state->race_destination != NULL && !state->created_race &&
        progress->written_bytes > 0) {
        GError *error = NULL;
        g_assert_true(g_file_set_contents(state->race_destination, "racer", 5, &error));
        g_assert_no_error(error);
        state->created_race = TRUE;
    }
}

static void
on_done(const SgJobResult *result, gpointer data)
{
    TestState *state = data;
    g_assert_false(state->finished);
    g_assert_nonnull(state->loop);
    state->finished = TRUE;
    state->success = result->success;
    state->bytes = result->written_bytes;
    state->total = result->total_bytes;
    state->peak = result->peak_buffered_bytes;
    state->pauses = result->backpressure_pauses;
    state->message = g_strdup(result->message);
    g_main_loop_quit(state->loop);
}

static gboolean
watchdog(gpointer data)
{
    TestState *state = data;
    g_main_loop_quit(state->loop);
    return G_SOURCE_REMOVE;
}

static void
assert_no_partial(const gchar *dir)
{
    GError *error = NULL;
    GDir *directory = g_dir_open(dir, 0, &error);
    g_assert_no_error(error);
    const gchar *name;
    while ((name = g_dir_read_name(directory)) != NULL) {
        g_assert_false(g_str_has_prefix(name, ".swiftget-part-"));
    }
    g_dir_close(directory);
}

/* Run a job on a private context; return the completed snapshot. */
static TestState
run_job_internal(const gchar *endpoint, const gchar *output, gboolean race)
{
    GError *error = NULL;
    GMainContext *context = g_main_context_new();
    GMainLoop *loop = g_main_loop_new(context, FALSE);
    SgNetwork *network = sg_network_new(context, &error);
    g_assert_no_error(error);
    g_assert_nonnull(network);

    TestState state = { .loop = loop, .total = -1,
                        .race_destination = race ? output : NULL };
    gchar *url = g_strconcat(g_getenv("SWIFTGET_TEST_BASE_URL"), endpoint, NULL);
    SgJobOptions options = {
        .url = url, .destination = output, .timeout_ms = 12000,
        .on_progress = on_progress, .on_done = on_done, .user_data = &state
    };
    SgDownloadJob *job = sg_download_job_start(network, context, &options, &error);
    g_assert_no_error(error);
    g_assert_nonnull(job);
    g_free(url);

    GSource *timer = g_timeout_source_new_seconds(15);
    g_source_set_callback(timer, watchdog, &state, NULL);
    g_source_attach(timer, context);
    g_main_loop_run(loop);
    g_source_destroy(timer);
    g_source_unref(timer);

    sg_download_job_free(job);
    g_assert_true(state.finished);
    g_assert_cmpuint(sg_network_active_count(network), ==, 0);
    g_assert_cmpuint(state.peak, <=, BUFFER_LIMIT);
    g_test_message("success=%d bytes=%" G_GUINT64_FORMAT
                   " peak=%" G_GSIZE_FORMAT " pauses=%" G_GUINT64_FORMAT " (%s)",
                   state.success, state.bytes, state.peak, state.pauses, state.message);

    sg_network_free(network);
    g_main_loop_unref(loop);
    g_main_context_unref(context);
    state.loop = NULL;
    return state;
}

static TestState
run_job(const gchar *endpoint, const gchar *output)
{
    return run_job_internal(endpoint, output, FALSE);
}

static gchar *
new_dir(void)
{
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("swiftget-file-test-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(dir);
    return dir;
}

static void
assert_saved(const gchar *endpoint, const gchar *expected, gsize size,
             gboolean total_known)
{
    gchar *dir = new_dir();
    gchar *path = g_build_filename(dir, "result.bin", NULL);
    TestState state = run_job(endpoint, path);
    g_assert_true(state.success);
    g_assert_cmpuint(state.bytes, ==, size);
    g_assert_cmpint(state.total, ==, total_known ? (gint64) size : -1);

    gchar *actual = NULL;
    gsize actual_size = 0;
    GError *error = NULL;
    g_assert_true(g_file_get_contents(path, &actual, &actual_size, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(actual_size, ==, size);
    g_assert_cmpint(memcmp(actual, expected, size), ==, 0);
    assert_no_partial(dir);

    g_free(actual);
    g_free(state.message);
    g_assert_cmpint(g_remove(path), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(path);
    g_free(dir);
}

static void
assert_rejected(const gchar *endpoint)
{
    gchar *dir = new_dir();
    gchar *path = g_build_filename(dir, "result.bin", NULL);
    TestState state = run_job(endpoint, path);
    g_assert_false(state.success);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    assert_no_partial(dir);
    g_free(state.message);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(path);
    g_free(dir);
}

static void test_small(void)
{
    assert_saved("/ok", "swiftget-fixture\n", 17, TRUE);
}

static void test_redirect(void)
{
    assert_saved("/redirect", "swiftget-fixture\n", 17, TRUE);
}

static void test_large(void)
{
    guint8 *pattern = g_malloc(LARGE_SIZE);
    for (gsize i = 0; i < LARGE_SIZE; ++i) {
        pattern[i] = (guint8) (i % 256);
    }
    /* Validate the complete binary file, not just its size. */
    assert_saved("/binary", (const gchar *) pattern, LARGE_SIZE, TRUE);
    g_free(pattern);
}

static void test_empty(void)
{
    assert_saved("/empty", "", 0, TRUE);
}

static void test_unknown(void)
{
    assert_saved("/unknown", "unknown-size\n", 13, FALSE);
}

static void test_http_error(void) { assert_rejected("/missing"); }
static void test_partial_response(void) { assert_rejected("/partial"); }
static void test_truncated(void) { assert_rejected("/truncated"); }
static void test_encoding(void) { assert_rejected("/encoded"); }

static void
test_existing(void)
{
    gchar *dir = new_dir();
    gchar *path = g_build_filename(dir, "existing.bin", NULL);
    GError *error = NULL;
    g_assert_true(g_file_set_contents(path, "keep", 4, &error));
    g_assert_no_error(error);

    TestState state = run_job("/ok", path);
    g_assert_false(state.success);

    gchar *content = NULL;
    g_assert_true(g_file_get_contents(path, &content, NULL, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(content, ==, "keep");
    assert_no_partial(dir);

    g_free(content);
    g_free(state.message);
    g_assert_cmpint(g_remove(path), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(path);
    g_free(dir);
}

static void
test_missing_parent(void)
{
    gchar *dir = new_dir();
    gchar *path = g_build_filename(dir, "absent", "result.bin", NULL);
    TestState state = run_job("/ok", path);
    g_assert_false(state.success);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    assert_no_partial(dir);
    g_free(state.message);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(path);
    g_free(dir);
}

static void
test_destination_race(void)
{
    gchar *dir = new_dir();
    gchar *path = g_build_filename(dir, "race.bin", NULL);
    /* /drip sends five bytes and then waits two seconds, allowing the progress
     * callback to create a colliding destination before publication. */
    TestState state = run_job_internal("/drip", path, TRUE);
    g_assert_true(state.created_race);
    g_assert_false(state.success);
    GError *error = NULL;
    gchar *content = NULL;
    g_assert_true(g_file_get_contents(path, &content, NULL, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(content, ==, "racer");
    assert_no_partial(dir);

    g_free(content);
    g_free(state.message);
    g_assert_cmpint(g_remove(path), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(path);
    g_free(dir);
}

static void
test_shutdown_pending(void)
{
    gchar *dir = new_dir();
    gchar *path = g_build_filename(dir, "pending.bin", NULL);
    gchar *url = g_strconcat(g_getenv("SWIFTGET_TEST_BASE_URL"), "/ok", NULL);
    GError *error = NULL;
    GMainContext *context = g_main_context_new();
    SgNetwork *network = sg_network_new(context, &error);
    g_assert_no_error(error);
    g_assert_nonnull(network);

    TestState state = { 0 };
    SgJobOptions options = {
        .url = url, .destination = path, .on_done = on_done, .user_data = &state
    };
    SgDownloadJob *job = sg_download_job_start(network, context, &options, &error);
    g_assert_no_error(error);
    g_assert_nonnull(job);
    sg_download_job_free(job);
    for (guint i = 0; i < 10 && g_main_context_iteration(context, FALSE); ++i) {
        /* No destroyed job sources may execute. */
    }
    g_assert_false(state.finished);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_assert_cmpuint(sg_network_active_count(network), ==, 0);
    assert_no_partial(dir);

    sg_network_free(network);
    g_main_context_unref(context);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_free(url);
    g_free(path);
    g_free(dir);
}

/* Deterministically pause the first chunk and verify exact replay. */
typedef struct {
    GMainLoop *loop;
    GMainContext *context;
    SgNetwork *network;
    SgTransferId id;
    gboolean initially_paused;
    gboolean completed;
    gboolean success;
    GByteArray *body;
} PauseState;

static gboolean
unpause_idle(gpointer data)
{
    PauseState *state = data;
    GError *error = NULL;
    g_assert_true(sg_network_unpause(state->network, state->id, &error));
    g_assert_no_error(error);
    return G_SOURCE_REMOVE;
}

static SgChunkAction
pause_chunk(SgTransferId id, const guint8 *data, gsize length, gpointer user_data)
{
    PauseState *state = user_data;
    g_assert_cmpuint(id, ==, state->id);
    if (!state->initially_paused) {
        state->initially_paused = TRUE;
        
        GSource *source = g_idle_source_new();

        g_source_set_priority(source, G_PRIORITY_DEFAULT);

        g_source_set_callback(source, unpause_idle, state, NULL);

        g_source_attach(source, state->context);
        g_source_unref(source);
        return SG_CHUNK_PAUSE;
    }
    g_assert_cmpuint(length, <=, G_MAXUINT);
    g_byte_array_append(state->body, data, (guint) length);
    return SG_CHUNK_ACCEPT;
}

static void
pause_done(SgTransferId id, const SgTransferResult *result, gpointer data)
{
    PauseState *state = data;
    g_assert_cmpuint(id, ==, state->id);
    state->completed = TRUE;
    state->success = result->status == SG_TRANSFER_SUCCESS;
    g_assert_cmpuint(result->received_bytes, ==, state->body->len);
    g_main_loop_quit(state->loop);
}

static gboolean
pause_watchdog(gpointer data)
{
    PauseState *state = data;
    g_main_loop_quit(state->loop);
    return G_SOURCE_REMOVE;
}

static void
test_pause_replay(void)
{
    GError *error = NULL;
    PauseState state = { .context = g_main_context_new(), .body = g_byte_array_new() };
    state.loop = g_main_loop_new(state.context, FALSE);
    state.network = sg_network_new(state.context, &error);
    g_assert_no_error(error);
    g_assert_nonnull(state.network);

    gchar *url = g_strconcat(g_getenv("SWIFTGET_TEST_BASE_URL"), "/ok", NULL);
    SgNetworkRequest request = {
        .url = url, .timeout_ms = 5000, .on_chunk = pause_chunk,
        .on_done = pause_done, .user_data = &state
    };
    state.id = sg_network_get(state.network, &request, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(state.id, >, 0);
    g_free(url);

    GSource *timer = g_timeout_source_new_seconds(8);
    g_source_set_callback(timer, pause_watchdog, &state, NULL);
    g_source_attach(timer, state.context);
    g_main_loop_run(state.loop);
    g_source_destroy(timer);
    g_source_unref(timer);

    g_assert_true(state.initially_paused);
    g_assert_true(state.completed);
    g_assert_true(state.success);
    g_assert_cmpuint(state.body->len, ==, 17);
    g_assert_cmpint(memcmp(state.body->data, "swiftget-fixture\n", 17), ==, 0);

    sg_network_free(state.network);
    g_byte_array_unref(state.body);
    g_main_loop_unref(state.loop);
    g_main_context_unref(state.context);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
    if (g_getenv("SWIFTGET_TEST_BASE_URL") == NULL || !sg_core_init()) {
        return 1;
    }
    g_test_add_func("/download/small", test_small);
    g_test_add_func("/download/redirect", test_redirect);
    g_test_add_func("/download/binary", test_large);
    g_test_add_func("/download/empty", test_empty);
    g_test_add_func("/download/unknown-size", test_unknown);
    g_test_add_func("/download/http-error", test_http_error);
    g_test_add_func("/download/partial-response", test_partial_response);
    g_test_add_func("/download/truncated", test_truncated);
    g_test_add_func("/download/content-encoding", test_encoding);
    g_test_add_func("/download/existing-file", test_existing);
    g_test_add_func("/download/missing-parent", test_missing_parent);
    g_test_add_func("/download/pause-replay", test_pause_replay);
    g_test_add_func("/download/destination-race", test_destination_race);
    g_test_add_func("/download/shutdown-pending", test_shutdown_pending);

    int result = g_test_run();
    sg_core_shutdown();
    return result;
}
