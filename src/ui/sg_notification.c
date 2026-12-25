#include "sg_notification.h"

void
sg_notification_terminal(GApplication *app, const SgManagerItem *item)
{
    /* Linux desktop ID is installed by CMake. Native macOS/Windows
     * integration needs a packaged app identity; use the in-app fallback
     * until that is implemented. No platform notification may block a job. */
#if defined(G_OS_UNIX) && !defined(__APPLE__)
    if (app == NULL || item == NULL || !g_application_get_is_registered(app) ||
        g_strcmp0(g_getenv("SWIFTGET_NOTIFY"), "1") != 0 ||
        (item->status != SG_DOWNLOAD_COMPLETED && item->status != SG_DOWNLOAD_FAILED))
        return;
    GNotification *n = g_notification_new(item->status == SG_DOWNLOAD_COMPLETED ?
                                           "Download completed" : "Download failed");
    gchar *name = item->destination != NULL ? g_filename_display_basename(item->destination) :
                                            g_strdup("Download");
    gchar *id = g_strdup_printf("download-%" G_GINT64_FORMAT, item->id);
    g_notification_set_body(n, name);
    g_application_send_notification(app, id, n);
    g_free(name);
    g_free(id);
    g_object_unref(n);
#else
    (void) app; (void) item;
#endif
}
