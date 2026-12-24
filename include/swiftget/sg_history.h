#ifndef SG_HISTORY_H
#define SG_HISTORY_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct {
    gint64 id;
    gint status;
    gchar *url;
    gchar *filename;     /* display only; may be invalid as a path */
    gchar *destination;  /* full absolute path, or NULL for invalid legacy rows */
    gint64 total_bytes;
    guint64 downloaded_bytes;
} SgHistoryItem;

/* Read the next bounded page in descending ID order. before_id=0 starts
 * at the newest row. Returns an owning array (including item strings).
 * Read-only connection, no history mutation. */
GPtrArray *sg_history_page(const gchar *database_path, gint64 before_id,
                          guint limit, GError **error);
void sg_history_item_free(SgHistoryItem *item);

G_END_DECLS
#endif
