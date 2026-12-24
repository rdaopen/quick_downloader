#include "sg_row.h"

struct _SgRow {
    GObject parent_instance;
    SgManagerItem item;
    gchar *url;
    gchar *destination;
    gchar *message;
    gchar *filename;
    gboolean managed;
};

G_DEFINE_TYPE(SgRow, sg_row, G_TYPE_OBJECT)
static guint changed_signal;

static void
sg_row_finalize(GObject *object)
{
    SgRow *r = SG_ROW(object);
    g_free(r->url);
    g_free(r->destination);
    g_free(r->message);
    g_free(r->filename);
    G_OBJECT_CLASS(sg_row_parent_class)->finalize(object);
}

static void
sg_row_class_init(SgRowClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = sg_row_finalize;
    changed_signal = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                  0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
sg_row_init(SgRow *r)
{
    r->item.total_bytes = -1;
}

static void
copy_item(SgRow *r, const SgManagerItem *item, gboolean managed, const gchar *filename)
{
    /* Copy before freeing old storage in case a caller passes an alias. */
    gchar *url = g_strdup(item->url);
    gchar *dest = g_strdup(item->destination);
    gchar *message = g_strdup(item->message);
    gchar *name;
    if (dest != NULL && *dest != '\0') name = g_filename_display_basename(dest);
    else name = g_utf8_make_valid(filename != NULL ? filename : "Unknown file", -1);
    SgManagerItem copy = *item;
    g_free(r->url);
    g_free(r->destination);
    g_free(r->message);
    g_free(r->filename);
    r->url = url;
    r->destination = dest;
    r->message = message;
    r->filename = name;
    r->item = copy;
    r->item.url = r->url;
    r->item.destination = r->destination;
    r->item.message = r->message;
    r->managed = managed;
}

SgRow *
sg_row_new(const SgManagerItem *item, gboolean managed, const gchar *filename)
{
    g_return_val_if_fail(item != NULL && item->id > 0, NULL);
    SgRow *r = g_object_new(SG_TYPE_ROW, NULL);
    copy_item(r, item, managed, filename);
    return r;
}

void
sg_row_update(SgRow *r, const SgManagerItem *item, gboolean managed)
{
    g_return_if_fail(SG_IS_ROW(r) && item != NULL && r->item.id == item->id);
    copy_item(r, item, managed, r->filename);
    g_signal_emit(r, changed_signal, 0);
}

const SgManagerItem *sg_row_item(SgRow *r) { return &r->item; }
gboolean sg_row_managed(SgRow *r) { return r->managed; }
const gchar *sg_row_filename(SgRow *r) { return r->filename; }

const gchar *
sg_row_status_text(SgRow *r)
{
    if (!r->managed && !sg_manager_is_terminal(r->item.status)) return "Interrupted";
    if (r->item.message != NULL && g_str_has_prefix(r->item.message, "Cancelling"))
        return "Cancelling";
    switch (r->item.status) {
    case SG_DOWNLOAD_QUEUED: return "Queued";
    case SG_DOWNLOAD_PREPARING: return "Preparing";
    case SG_DOWNLOAD_DOWNLOADING: return "Downloading";
    case SG_DOWNLOAD_PAUSING: return "Pausing";
    case SG_DOWNLOAD_PAUSED: return "Paused";
    case SG_DOWNLOAD_COMPLETED: return "Completed";
    case SG_DOWNLOAD_FAILED: return "Failed";
    case SG_DOWNLOAD_CANCELLED: return "Cancelled";
    default: return "Unknown";
    }
}

gdouble
sg_row_fraction(SgRow *r)
{
    if (r->item.status == SG_DOWNLOAD_COMPLETED) return 1.0;
    if (r->item.total_bytes <= 0) return 0.0;
    return MIN(1.0, (gdouble) r->item.downloaded_bytes / (gdouble) r->item.total_bytes);
}
