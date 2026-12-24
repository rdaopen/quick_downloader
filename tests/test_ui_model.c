#include "sg_row.h"
#include <glib.h>

static void
changed(SgRow *row, gpointer data)
{
    guint *count = data;
    g_assert_nonnull(sg_row_item(row));
    (*count)++;
}

static void
test_snapshot(void)
{
    gchar *url = g_strdup("https://example.org/file");
    gchar *file = g_build_filename(g_get_tmp_dir(), "test.zip", NULL);
    gchar *message = g_strdup("Downloading");
    SgManagerItem item = { .id = 1, .url = url, .destination = file, .message = message,
        .status = SG_DOWNLOAD_DOWNLOADING, .total_bytes = 100, .downloaded_bytes = 50 };
    SgRow *row = sg_row_new(&item, TRUE, NULL);
    g_free(url); g_free(file); g_free(message);
    g_assert_cmpstr(sg_row_item(row)->url, ==, "https://example.org/file");
    g_assert_cmpstr(sg_row_filename(row), ==, "test.zip");
    g_assert_cmpfloat(sg_row_fraction(row), ==, 0.5);
    guint count = 0;
    g_signal_connect(row, "changed", G_CALLBACK(changed), &count);
    item = *sg_row_item(row);
    item.downloaded_bytes = 100;
    item.status = SG_DOWNLOAD_COMPLETED;
    sg_row_update(row, &item, TRUE);
    g_assert_cmpuint(count, ==, 1);
    g_assert_cmpfloat(sg_row_fraction(row), ==, 1.0);
    g_assert_cmpstr(sg_row_status_text(row), ==, "Completed");
    g_object_unref(row);
}

static void
test_unknown(void)
{
    SgManagerItem item = { .id = 2, .status = SG_DOWNLOAD_DOWNLOADING,
                           .total_bytes = -1, .downloaded_bytes = 50 };
    SgRow *row = sg_row_new(&item, FALSE, "old.bin");
    g_assert_cmpstr(sg_row_status_text(row), ==, "Interrupted");
    g_assert_cmpstr(sg_row_filename(row), ==, "old.bin");
    g_assert_cmpfloat(sg_row_fraction(row), ==, 0.0);
    g_assert_false(sg_row_managed(row));
    g_object_unref(row);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/ui-model/snapshot", test_snapshot);
    g_test_add_func("/ui-model/unknown", test_unknown);
    return g_test_run();
}
