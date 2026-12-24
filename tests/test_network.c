#include <glib.h>
#include <string.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_network.h"

typedef struct {
    GMainContext *context;
    GMainLoop *loop;
    SgNetwork *network;
    guint expected;
    guint completions;
    gboolean timed_out;
} TestRun;

typedef struct {
    TestRun *run;
    SgTransferId id;
    GByteArray *body;
    guint completions;
    SgTransferStatus status;
    glong http_status;
    gint transport_code;
    guint64 bytes;
    gboolean reject_body;
    gboolean cancel_on_data;
    gboolean cancel_scheduled;
} TestRequest;

static TestRun *
run_new(guint expected)
{
    TestRun *run = g_new0(TestRun, 1);
    run->expected = expected;
    /* A private context catches accidental use of the default context. */
    run->context = g_main_context_new();
    run->loop = g_main_loop_new(run->context, FALSE);

    GError *error = NULL;
    run->network = sg_network_new(run->context, &error);
    g_assert_no_error(error);
    g_assert_nonnull(run->network);
    return run;
}

static TestRequest *
request_new(TestRun *run)
{
    TestRequest *request = g_new0(TestRequest, 1);
    request->run = run;
    request->body = g_byte_array_new();
    return request;
}

static void
request_free(TestRequest *request)
{
    g_byte_array_unref(request->body);
    g_free(request);
}

static void
run_free(TestRun *run)
{
    sg_network_free(run->network);
    g_main_loop_unref(run->loop);
    g_main_context_unref(run->context);
    g_free(run);
}

static gboolean
cancel_idle(gpointer data)
{
    TestRequest *request = data;
    GError *error = NULL;
    g_assert_true(sg_network_cancel(request->run->network,
                                    request->id, &error));
    g_assert_no_error(error);
    return G_SOURCE_REMOVE;
}

static gboolean
on_data(SgTransferId id, const guint8 *data, gsize length,
        gpointer user_data)
{
    TestRequest *request = user_data;
    g_assert_cmpuint(id, ==, request->id);

    if (request->reject_body) {
        return FALSE;
    }
    g_assert_cmpuint(length, <=, G_MAXUINT);
    g_byte_array_append(request->body, data, (guint) length);

    if (request->cancel_on_data && !request->cancel_scheduled) {
        request->cancel_scheduled = TRUE;
        GSource *source = g_idle_source_new();
        g_source_set_callback(source, cancel_idle, request, NULL);
        g_assert_cmpuint(g_source_attach(source, request->run->context), >, 0);
        g_source_unref(source);
    }
    return TRUE;
}

static void
on_done(SgTransferId id, const SgTransferResult *result, gpointer data)
{
    TestRequest *request = data;
    g_assert_cmpuint(id, ==, request->id);
    g_assert_cmpuint(request->completions, ==, 0);

    request->completions++;
    request->status = result->status;
    request->http_status = result->http_status;
    request->transport_code = result->transport_code;
    request->bytes = result->received_bytes;

    g_test_message("transfer %" G_GUINT64_FORMAT ": status=%d HTTP=%ld bytes=%"
                   G_GUINT64_FORMAT " (%s)", id, result->status,
                   result->http_status, result->received_bytes,
                   result->message);

    request->run->completions++;
    if (request->run->completions >= request->run->expected) {
        g_main_loop_quit(request->run->loop);
    }
}

static void
request_start(TestRequest *request, const gchar *path, glong timeout_ms)
{
    gchar *url = g_strconcat(g_getenv("SWIFTGET_TEST_BASE_URL"), path, NULL);
    SgNetworkRequest options = {
        .url = url,
        .timeout_ms = timeout_ms,
        .on_data = on_data,
        .on_done = on_done,
        .user_data = request
    };

    GError *error = NULL;
    request->id = sg_network_get(request->run->network, &options, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(request->id, >, 0);
    g_free(url); /* URL must have been copied by the engine. */
}

static gboolean
watchdog(gpointer data)
{
    TestRun *run = data;
    run->timed_out = TRUE;
    g_main_loop_quit(run->loop);
    return G_SOURCE_REMOVE;
}

static void
run_wait(TestRun *run)
{
    if (run->completions < run->expected) {
        GSource *source = g_timeout_source_new_seconds(8);
        g_source_set_callback(source, watchdog, run, NULL);
        g_assert_cmpuint(g_source_attach(source, run->context), >, 0);
        g_main_loop_run(run->loop);
        g_source_destroy(source);
        g_source_unref(source);
    }

    g_assert_false(run->timed_out);
    g_assert_cmpuint(run->completions, ==, run->expected);
    g_assert_cmpuint(sg_network_active_count(run->network), ==, 0);
}

static void
assert_body(TestRequest *request, const gchar *expected)
{
    gsize length = strlen(expected);
    g_assert_cmpuint(request->body->len, ==, length);
    g_assert_cmpuint(request->bytes, ==, length);
    g_assert_cmpint(memcmp(request->body->data, expected, length), ==, 0);
}

static void
test_success_and_redirect(void)
{
    TestRun *run = run_new(2);
    TestRequest *a = request_new(run);
    TestRequest *b = request_new(run);

    request_start(a, "/ok", 4000);
    request_start(b, "/redirect", 4000);
    run_wait(run);

    g_assert_cmpint(a->status, ==, SG_TRANSFER_SUCCESS);
    g_assert_cmpint(b->status, ==, SG_TRANSFER_SUCCESS);
    g_assert_cmpint(a->http_status, ==, 200);
    g_assert_cmpint(b->http_status, ==, 200);
    assert_body(a, "swiftget-fixture\n");
    assert_body(b, "swiftget-fixture\n");

    request_free(a);
    request_free(b);
    run_free(run);
}

static void
test_concurrent(void)
{
    TestRun *run = run_new(2);
    TestRequest *a = request_new(run);
    TestRequest *b = request_new(run);

    /* The server releases either response only when BOTH handlers arrive. */
    request_start(a, "/pair?first", 6000);
    request_start(b, "/pair?second", 6000);
    g_assert_cmpuint(sg_network_active_count(run->network), ==, 2);
    run_wait(run);

    g_assert_cmpint(a->status, ==, SG_TRANSFER_SUCCESS);
    g_assert_cmpint(b->status, ==, SG_TRANSFER_SUCCESS);
    assert_body(a, "parallel-ok\n");
    assert_body(b, "parallel-ok\n");

    request_free(a);
    request_free(b);
    run_free(run);
}

static void
test_http_error(void)
{
    TestRun *run = run_new(1);
    TestRequest *request = request_new(run);
    request_start(request, "/missing", 4000);
    run_wait(run);

    g_assert_cmpint(request->status, ==, SG_TRANSFER_HTTP_ERROR);
    g_assert_cmpint(request->http_status, ==, 404);
    g_assert_cmpuint(request->body->len, ==, 0);
    g_assert_cmpuint(request->bytes, ==, 0);

    request_free(request);
    run_free(run);
}

static void
test_redirect_protocol_rejected(void)
{
    TestRun *run = run_new(1);
    TestRequest *request = request_new(run);
    request_start(request, "/blocked-redirect", 4000);
    run_wait(run);

    g_assert_cmpint(request->status, ==, SG_TRANSFER_NETWORK_ERROR);
    g_assert_cmpuint(request->body->len, ==, 0);

    request_free(request);
    run_free(run);
}

static void
test_timeout(void)
{
    TestRun *run = run_new(1);
    TestRequest *request = request_new(run);
    request_start(request, "/slow", 150);
    run_wait(run);

    g_assert_cmpint(request->status, ==, SG_TRANSFER_NETWORK_ERROR);
    g_assert_cmpint(request->transport_code, !=, 0);

    request_free(request);
    run_free(run);
}

static void
test_sink_error(void)
{
    TestRun *run = run_new(1);
    TestRequest *request = request_new(run);
    request->reject_body = TRUE;
    request_start(request, "/ok", 4000);
    run_wait(run);

    g_assert_cmpint(request->status, ==, SG_TRANSFER_SINK_ERROR);
    g_assert_cmpuint(request->bytes, ==, 0);
    g_assert_cmpuint(request->body->len, ==, 0);

    request_free(request);
    run_free(run);
}

static void
test_cancel_active(void)
{
    TestRun *run = run_new(1);
    TestRequest *request = request_new(run);
    request->cancel_on_data = TRUE;
    request_start(request, "/drip", 4000);
    run_wait(run);

    g_assert_true(request->cancel_scheduled);
    g_assert_cmpint(request->status, ==, SG_TRANSFER_CANCELLED);
    g_assert_cmpuint(request->bytes, >, 0);
    g_assert_cmpuint(request->bytes, <, 10);
    g_assert_cmpuint(request->completions, ==, 1);

    GError *error = NULL;
    g_assert_false(sg_network_cancel(run->network, request->id, &error));
    g_assert_error(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_NOT_FOUND);
    g_clear_error(&error);

    request_free(request);
    run_free(run);
}

static void
test_cancel_queued(void)
{
    TestRun *run = run_new(1);
    TestRequest *request = request_new(run);
    request_start(request, "/ok", 4000);

    GError *error = NULL;
    g_assert_true(sg_network_cancel(run->network, request->id, &error));
    g_assert_no_error(error);
    run_wait(run);

    g_assert_cmpint(request->status, ==, SG_TRANSFER_CANCELLED);
    g_assert_cmpuint(request->bytes, ==, 0);
    g_assert_cmpuint(request->completions, ==, 1);
    request_free(request);
    run_free(run);
}

static void
test_invalid_url(void)
{
    TestRun *run = run_new(0);
    TestRequest *request = request_new(run);
    const gchar *invalid[] = {
        "file:///fixture", "ftp://example.test/x", "https://user:pass@example.test/x",
        "not-a-url"
    };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); ++i) {
        SgNetworkRequest options = {
            .url = invalid[i],
            .on_data = on_data,
            .on_done = on_done,
            .user_data = request
        };
        GError *error = NULL;
        g_assert_cmpuint(sg_network_get(run->network, &options, &error), ==, 0);
        g_assert_error(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }

    g_assert_cmpuint(sg_network_active_count(run->network), ==, 0);
    g_assert_cmpuint(request->completions, ==, 0);
    request_free(request);
    run_free(run);
}

static void
test_shutdown_pending(void)
{
    TestRun *run = run_new(0);
    TestRequest *request = request_new(run);
    request_start(request, "/ok", 4000);

    sg_network_free(run->network);
    run->network = NULL;

    /* A timer/source left alive here could call into freed engine memory. */
    for (guint i = 0; i < 10; ++i) {
        if (!g_main_context_iteration(run->context, FALSE)) {
            break;
        }
    }

    g_assert_cmpuint(request->completions, ==, 0);
    request_free(request);
    run_free(run);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
    if (g_getenv("SWIFTGET_TEST_BASE_URL") == NULL) {
        g_printerr("Run via CTest or the supplied local HTTP fixture runner.\n");
        return 1;
    }

    if (!sg_core_init()) {
        return 1;
    }

    g_test_add_func("/network/success-redirect", test_success_and_redirect);
    g_test_add_func("/network/concurrent", test_concurrent);
    g_test_add_func("/network/http-error", test_http_error);
    g_test_add_func("/network/blocked-redirect", test_redirect_protocol_rejected);
    g_test_add_func("/network/timeout", test_timeout);
    g_test_add_func("/network/sink-error", test_sink_error);
    g_test_add_func("/network/cancel-active", test_cancel_active);
    g_test_add_func("/network/cancel-queued", test_cancel_queued);
    g_test_add_func("/network/invalid-url", test_invalid_url);
    g_test_add_func("/network/shutdown-pending", test_shutdown_pending);

    int result = g_test_run();
    sg_core_shutdown();
    return result;
}
