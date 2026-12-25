#ifndef SG_MANAGER_H
#define SG_MANAGER_H

#include <glib.h>
#include "swiftget/sg_database.h"
#include "swiftget/sg_repository.h"
#include "swiftget/sg_network.h"

G_BEGIN_DECLS

typedef struct SgManager SgManager;

typedef struct {
    gint64 id;                /* SQLite download row ID */
    gint status;              /* SG_DOWNLOAD_* repository status */
    const gchar *url;         /* borrowed */
    const gchar *destination; /* borrowed */
    gint64 total_bytes;       /* -1 if unknown */
    guint64 downloaded_bytes;
    guint64 speed_bytes_sec;
    guint retries;
    guint segments_total;
    guint segments_completed;
    guint segment_retries;
    const gchar *message;     /* borrowed */
} SgManagerItem;

/* Called on the owner thread; view is borrowed. Querying is allowed, but
 * mutating/freeing the manager or iterating the context is not. */
typedef void (*SgManagerEventFunc)(const SgManagerItem *item, gpointer user_data);

typedef struct {
    guint max_active;         /* 1..16; default 3 when options is NULL */
    guint max_retries;        /* additional attempts, 0..10; default 2 */
    glong timeout_ms;         /* 0 = no overall timeout */
    SgManagerEventFunc on_event;
    gpointer user_data;
    /* Exact filename passed to sg_database_open; NULL keeps M5 in-memory mode.
     * Recovery uses a separate serialized connection to this same database. */
    const gchar *recovery_path;
    guint max_segments; /* 0/1 = single-stream, 2..8 = segments on eligible files */
    gint64 segment_min_file_size; /* 0 = 8 MiB */
} SgManagerOptions;

/* Borrow database/network, own context ref and jobs. All calls must be on
 * the same owner thread as network/context and SQLite repository. */
SgManager *sg_manager_new(SgDatabase *database, SgNetwork *network,
                         GMainContext *context, const SgManagerOptions *options,
                         GError **error);
void sg_manager_free(SgManager *manager);
/* Owner thread only; replace the optional listener outside its callback.
 * A NULL callback disconnects it. The manager never owns user_data. */
void sg_manager_set_event_callback(SgManager *manager, SgManagerEventFunc callback,
                                   gpointer user_data);

gint64 sg_manager_enqueue(SgManager *manager, const gchar *url,
                          const gchar *destination, GError **error);
gboolean sg_manager_pause(SgManager *manager, gint64 id, GError **error);
gboolean sg_manager_resume(SgManager *manager, gint64 id, GError **error);
gboolean sg_manager_cancel(SgManager *manager, gint64 id, GError **error);
gboolean sg_manager_retry(SgManager *manager, gint64 id, GError **error);
/* Retire a terminal managed row from history, without deleting its file. */
gboolean sg_manager_remove(SgManager *manager, gint64 id, GError **error);

/* Snapshot strings are borrowed until the next mutation or manager free. */
gboolean sg_manager_get(SgManager *manager, gint64 id, SgManagerItem *out);
guint sg_manager_active_count(const SgManager *manager);
/* Caller owns the array of gint64 IDs, including restored downloads. */
GArray *sg_manager_list_ids(SgManager *manager);
gboolean sg_manager_is_terminal(gint status);
const gchar *sg_manager_fault(const SgManager *manager);

G_END_DECLS
#endif
