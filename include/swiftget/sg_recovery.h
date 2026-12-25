#ifndef SG_RECOVERY_H
#define SG_RECOVERY_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct SgRecovery SgRecovery;

typedef enum {
    SG_RECOVERY_NONE = 0,
    SG_RECOVERY_PREFIX = 1,
    SG_RECOVERY_PUBLISH_READY = 2
} SgRecoveryPhase;

/* Recovery data uses SQLite signed lengths, but filesystem identifiers
 * are stored as canonical decimal strings to avoid signed overflow. */
typedef struct {
    gint64 id;
    gint status;
    gchar *url;
    gchar *destination;
    gchar *partial_path;
    gchar *etag;
    gchar *effective_url;
    gchar *device;
    gchar *inode;
    guint64 bytes;
    gint64 total;
    SgRecoveryPhase phase;
    gboolean cancel_intent;
    guint segment_count;   /* 0 for single-stream checkpoint */
    guint segment_mask;    /* completed and synced ranges, bit per index */
} SgRecoveryRecord;

/* Open the SAME existing SQLite file as the M2 database. Platform lock prevents
 * concurrent recovery/manager writers through this API. No schema change to
 * existing tables; the recovery table is an additive, versioned extension. */
SgRecovery *sg_recovery_open(const gchar *database_path, GError **error);
void sg_recovery_close(SgRecovery *store);

/* The store serializes its connection; methods may be used by writer
 * threads as well as the manager. The store outlives all jobs. */
gboolean sg_recovery_track(SgRecovery *store, gint64 id, const gchar *url,
                           const gchar *destination, GError **error);
gboolean sg_recovery_checkpoint(SgRecovery *store, gint64 id,
    const gchar *partial_path, const gchar *etag, const gchar *effective_url,
    const gchar *device, const gchar *inode, guint64 bytes, gint64 total,
    SgRecoveryPhase phase, GError **error);
gboolean sg_recovery_clear_checkpoint(SgRecovery *store, gint64 id, GError **error);
/* For a newly prepared sparse file, first checkpoint its identity with
 * bytes=0, known total and strong validator, then initialize this child row.
 * Only completed and synchronized segments may set a bit. */
gboolean sg_recovery_segment_init(SgRecovery *store, gint64 id, guint count, GError **error);
gboolean sg_recovery_segment_complete(SgRecovery *store, gint64 id, guint index, GError **error);
gboolean sg_recovery_valid_segments(const SgRecoveryRecord *record);
gboolean sg_recovery_set_cancel_intent(SgRecovery *store, gint64 id, GError **error);
gboolean sg_recovery_forget(SgRecovery *store, gint64 id, GError **error);

/* Returns all incomplete rows, including M5 rows without a recovery record.
 * The array owns records. A non-NULL result may be empty. */
GPtrArray *sg_recovery_load(SgRecovery *store, GError **error);
void sg_recovery_record_free(SgRecoveryRecord *record);

/* Filesystem reconciliation: accept only recorded, same-directory regular
 * files. Truncate uncheckpointed tail in the writer, not in this function.
 * Never delete a replacement file or a destination. */
gboolean sg_recovery_owned_partial(const SgRecoveryRecord *record);
gboolean sg_recovery_valid_prefix(const SgRecoveryRecord *record);
void sg_recovery_discard_partial(const SgRecoveryRecord *record);

/* If a complete, synced proof exists, confirm the destination's identity
 * or publish the exact matching partial without replacing any file. */
gboolean sg_recovery_reconcile_publication(const SgRecoveryRecord *record, GError **error);
gboolean sg_recovery_sync_parent(const gchar *path, GError **error);

G_END_DECLS
#endif
