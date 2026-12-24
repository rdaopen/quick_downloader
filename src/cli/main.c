#include <stdlib.h>
#include <glib.h>

#include "swiftget/sg_core.h"
#include "swiftget/sg_network.h"
#include "swiftget/sg_download_job.h"

typedef struct {
    GMainLoop *loop;
    gboolean success;
} Cli;

static void
progress(const SgJobProgress *progress, gpointer data)
{
    (void) data;
    if (progress->total_bytes > 0) {
        gdouble percent = 100.0 * (gdouble) progress->written_bytes /
            (gdouble) progress->total_bytes;
        g_printerr("\r%6.1f%%  %" G_GUINT64_FORMAT "/%" G_GINT64_FORMAT
                   " bytes  %.2f MiB/s   ",
                   percent, progress->written_bytes, progress->total_bytes,
                   (gdouble) progress->speed_bytes_sec / (1024.0 * 1024.0));
    } else {
        g_printerr("\r%" G_GUINT64_FORMAT " bytes  %.2f MiB/s   ",
                   progress->written_bytes,
                   (gdouble) progress->speed_bytes_sec / (1024.0 * 1024.0));
    }
}

static void
completed(const SgJobResult *result, gpointer data)
{
    Cli *cli = data;
    cli->success = result->success;
    g_printerr("\n");
    if (result->success) {
        g_print("Saved: %s\nBytes: %" G_GUINT64_FORMAT
                "\nPeak queued/in-flight payload: %" G_GSIZE_FORMAT
                " bytes\nBackpressure pauses: %" G_GUINT64_FORMAT "\n",
                result->destination, result->written_bytes,
                result->peak_buffered_bytes, result->backpressure_pauses);
    } else {
        g_printerr("Download failed: %s\n", result->message);
    }
    g_main_loop_quit(cli->loop);
}

int
main(int argc, char *argv[])
{
    if (argc != 3) {
        g_printerr("Usage: %s HTTP_URL OUTPUT_FILE\n", argv[0]);
        return EXIT_FAILURE;
    }

    if (!sg_core_init()) {
        return EXIT_FAILURE;
    }
    GError *error = NULL;
    GMainContext *context = g_main_context_default();
    SgNetwork *network = sg_network_new(context, &error);
    if (network == NULL) {
        g_printerr("Cannot initialize network: %s\n", error->message);
        g_clear_error(&error);
        sg_core_shutdown();
        return EXIT_FAILURE;
    }
    Cli cli = { .loop = g_main_loop_new(context, FALSE) };

    SgJobOptions options = {
        .url = argv[1],
        .destination = argv[2],
        .timeout_ms = 0,
        .on_progress = progress,
        .on_done = completed,
        .user_data = &cli
    };
    SgDownloadJob *job = sg_download_job_start(network, context, &options, &error);
    if (job != NULL) {
        g_main_loop_run(cli.loop);
        sg_download_job_free(job);
    } else {
        g_printerr("Cannot start download: %s\n", error->message);
        g_clear_error(&error);
    }

    g_main_loop_unref(cli.loop);
    sg_network_free(network);
    sg_core_shutdown();
    return cli.success ? EXIT_SUCCESS : EXIT_FAILURE;
}
