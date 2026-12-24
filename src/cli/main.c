#include <stdlib.h>
#include <glib.h>
#ifdef G_OS_UNIX
#include <glib-unix.h>
#include <signal.h>
#endif

#include "swiftget/sg_core.h"
#include "swiftget/sg_database.h"
#include "swiftget/sg_network.h"
#include "swiftget/sg_manager.h"

typedef struct {
    SgManager *manager;
    GMainLoop *loop;
    GArray *ids;
    gboolean success;
    gboolean interrupted;
} Cli;

static void
event(const SgManagerItem *item, gpointer data)
{
    (void) data;
    if (item->status == SG_DOWNLOAD_COMPLETED) {
        if (item->segments_total > 0)
            g_print("Saved: %s (%" G_GUINT64_FORMAT " bytes; %u segments; %u segment retries)\n",
                    item->destination, item->downloaded_bytes, item->segments_total, item->segment_retries);
        else
            g_print("Saved: %s (%" G_GUINT64_FORMAT " bytes; single stream)\n",
                    item->destination, item->downloaded_bytes);
    } else if (item->status == SG_DOWNLOAD_FAILED ||
               item->status == SG_DOWNLOAD_CANCELLED) {
        g_printerr("%s: %s\n", item->destination, item->message);
    } else if (item->status == SG_DOWNLOAD_QUEUED && item->retries > 0) {
        g_printerr("%s: %s (retry %u)\n", item->destination, item->message, item->retries);
    }
}

static gboolean
check_finished(gpointer data)
{
    Cli *cli = data;
    const gchar *fault = sg_manager_fault(cli->manager);
    if (fault != NULL) {
        g_printerr("Database fault: %s\n", fault);
        cli->success = FALSE;
        g_main_loop_quit(cli->loop);
        return G_SOURCE_CONTINUE;
    }
    gboolean success = !cli->interrupted;
    for (guint i = 0; i < cli->ids->len; i++) {
        SgManagerItem item;
        gint64 id = g_array_index(cli->ids, gint64, i);
        if (!sg_manager_get(cli->manager, id, &item)) return G_SOURCE_CONTINUE;
        /* Deliberately paused records remain paused and do not block CLI exit. */
        if (item.status == SG_DOWNLOAD_PAUSED) continue;
        if (!sg_manager_is_terminal(item.status)) return G_SOURCE_CONTINUE;
        if (item.status != SG_DOWNLOAD_COMPLETED) success = FALSE;
    }
    cli->success = success;
    g_main_loop_quit(cli->loop);
    return G_SOURCE_CONTINUE;
}

#ifdef G_OS_UNIX
static gboolean
interrupt(gpointer data)
{
    Cli *cli = data;
    cli->interrupted = TRUE;
    for (guint i = 0; i < cli->ids->len; i++) {
        gint64 id = g_array_index(cli->ids, gint64, i);
        SgManagerItem item;
        if (sg_manager_get(cli->manager, id, &item) &&
            !sg_manager_is_terminal(item.status)) {
            (void) sg_manager_cancel(cli->manager, id, NULL);
        }
    }
    return G_SOURCE_CONTINUE;
}
#endif

int
main(int argc, char *argv[])
{
    gint jobs = 3;
    gint retries = 2;
    gint segments = 4;
    gint min_mib = 8;
    gchar *database_path = NULL;
    gboolean recover_only = FALSE;
    gboolean resume_paused = FALSE;
    GOptionEntry options[] = {
        { "jobs", 'j', 0, G_OPTION_ARG_INT, &jobs, "Concurrent downloads (1-16)", "N" },
        { "retries", 0, 0, G_OPTION_ARG_INT, &retries, "Additional retry attempts (0-10)", "N" },
        { "segments", 's', 0, G_OPTION_ARG_INT, &segments, "Ranges per eligible download (1-8)", "N" },
        { "segment-min-mib", 0, 0, G_OPTION_ARG_INT, &min_mib, "Minimum file size for segmentation (2-1024 MiB)", "MIB" },
        { "database", 0, 0, G_OPTION_ARG_FILENAME, &database_path, "SQLite database path", "FILE" },
        { "recover", 0, 0, G_OPTION_ARG_NONE, &recover_only, "Recover pending downloads without adding URLs", NULL },
        { "resume-paused", 0, 0, G_OPTION_ARG_NONE, &resume_paused, "Also resume explicitly paused downloads", NULL },
        { NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
    };
    GError *error = NULL;
    GOptionContext *args = g_option_context_new("HTTP_URL OUTPUT_FILE [HTTP_URL OUTPUT_FILE ...]");
    g_option_context_add_main_entries(args, options, NULL);
    if (!g_option_context_parse(args, &argc, &argv, &error) ||
        (argc < 3 && !recover_only && !resume_paused) ||
        (argc - 1) % 2 != 0 || jobs < 1 || jobs > 16 ||
        retries < 0 || retries > 10 || segments < 1 || segments > 8 || min_mib < 2 || min_mib > 1024) {
        gchar *help = g_option_context_get_help(args, TRUE, NULL);
        g_printerr("%s\n%s", error != NULL ? error->message : "Invalid arguments", help);
        g_free(help);
        g_clear_error(&error);
        g_option_context_free(args);
        g_free(database_path);
        return EXIT_FAILURE;
    }
    g_option_context_free(args);

    if (!sg_core_init()) {
        g_free(database_path);
        return EXIT_FAILURE;
    }
    SgDatabase *database = database_path != NULL
        ? sg_database_open(database_path, &error) : sg_database_open_default(&error);
    if (database_path == NULL)
        database_path = g_build_filename(g_get_user_data_dir(), "swiftget", "swiftget.db", NULL);
    if (database == NULL) {
        g_printerr("Database initialization failed: %s\n", error != NULL ? error->message : "Unknown error");
        g_clear_error(&error);
        g_free(database_path);
        sg_core_shutdown();
        return EXIT_FAILURE;
    }

    GMainContext *context = g_main_context_default();
    SgNetwork *network = sg_network_new(context, &error);
    if (network == NULL) {
        g_printerr("Network initialization failed: %s\n", error != NULL ? error->message : "Unknown error");
        g_clear_error(&error);
        sg_database_close(database);
        g_free(database_path);
        sg_core_shutdown();
        return EXIT_FAILURE;
    }

    Cli cli = { .loop = g_main_loop_new(context, FALSE),
                .ids = g_array_new(FALSE, FALSE, sizeof(gint64)) };
    SgManagerOptions config = { .max_active = (guint) jobs,
        .max_retries = (guint) retries, .on_event = event, .user_data = &cli,
        .max_segments = (guint) segments, .segment_min_file_size = (gint64) min_mib * 1024 * 1024 };
#ifdef G_OS_UNIX
    config.recovery_path = database_path;
#else
    if (recover_only || resume_paused) {
        g_printerr("Persistent recovery is not available on this platform in M6.\n");
        g_array_unref(cli.ids);
        g_main_loop_unref(cli.loop);
        sg_network_free(network);
        sg_database_close(database);
        g_free(database_path);
        sg_core_shutdown();
        return EXIT_FAILURE;
    }
#endif
    cli.manager = sg_manager_new(database, network, context, &config, &error);
    g_free(database_path);
    gboolean valid = cli.manager != NULL;
    guint restored_count = 0;
    if (valid) {
        g_array_unref(cli.ids);
        cli.ids = sg_manager_list_ids(cli.manager);
        restored_count = cli.ids->len;
        for (guint i = 0; valid && i < restored_count; i++) {
            gint64 id = g_array_index(cli.ids, gint64, i);
            SgManagerItem item;
            if (!sg_manager_get(cli.manager, id, &item)) continue;
            if (sg_manager_is_terminal(item.status)) {
                event(&item, &cli);
            } else if (item.status == SG_DOWNLOAD_PAUSED) {
                if (resume_paused) {
                    valid = sg_manager_resume(cli.manager, id, &error);
                } else {
                    g_print("Restored paused: %s (use --resume-paused)\n", item.destination);
                }
            } else {
                g_print("Recovered: %s (%" G_GUINT64_FORMAT " durable bytes)\n",
                        item.destination, item.downloaded_bytes);
            }
        }
    }
    for (gint i = 1; valid && i < argc; i += 2) {
        gint64 id = sg_manager_enqueue(cli.manager, argv[i], argv[i + 1], &error);
        if (id <= 0) valid = FALSE;
        else g_array_append_val(cli.ids, id);
    }
    if (valid) {
        guint poll_id = g_timeout_add(100, check_finished, &cli);
#ifdef G_OS_UNIX
        guint signal_id = g_unix_signal_add(SIGINT, interrupt, &cli);
#endif
        g_main_loop_run(cli.loop);
#ifdef G_OS_UNIX
        g_source_remove(signal_id);
#endif
        g_source_remove(poll_id);
    } else {
        g_printerr("Cannot queue downloads: %s\n", error != NULL ? error->message : "Unknown error");
        for (guint i = restored_count; i < cli.ids->len; i++)
            (void) sg_manager_cancel(cli.manager, g_array_index(cli.ids, gint64, i), NULL);
        g_clear_error(&error);
    }
    sg_manager_free(cli.manager);
    g_array_unref(cli.ids);
    g_main_loop_unref(cli.loop);
    sg_network_free(network);
    sg_database_close(database);
    sg_core_shutdown();
    return cli.success ? EXIT_SUCCESS : EXIT_FAILURE;
}
