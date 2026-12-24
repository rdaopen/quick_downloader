#ifndef SG_DOWNLOAD_JOB_H
#define SG_DOWNLOAD_JOB_H

#include <glib.h>
#include "swiftget/sg_network.h"
#include "swiftget/sg_recovery.h"

G_BEGIN_DECLS

typedef struct SgDownloadJob SgDownloadJob;
typedef struct SgJobResume SgJobResume;

typedef enum {
    SG_JOB_FAILED, SG_JOB_COMPLETED, SG_JOB_PAUSED, SG_JOB_CANCELLED
} SgJobOutcome;

typedef struct {
    guint64 written_bytes;  /* successful writes, not durable until final sync */
    gint64 total_bytes;     /* -1 if unknown */
    guint64 speed_bytes_sec;
    gsize buffered_bytes;
    guint64 backpressure_pauses;
} SgJobProgress;

typedef struct {
    gboolean success;
    const gchar *destination;
    const gchar *message;
    guint64 written_bytes;
    gint64 total_bytes;
    gsize peak_buffered_bytes;
    guint64 backpressure_pauses;
    SgJobOutcome outcome;
    gboolean retryable;
    gboolean restart_required;
    gboolean recovery_failed;
} SgJobResult;

typedef void (*SgJobProgressFunc)(const SgJobProgress *progress, gpointer data);
typedef void (*SgJobDoneFunc)(const SgJobResult *result, gpointer data);

typedef struct {
    const gchar *url;
    const gchar *destination; /* full output filename; never overwritten */
    glong timeout_ms;
    SgJobProgressFunc on_progress;
    SgJobDoneFunc on_done;
    gpointer user_data;
    /* Optional pointer to owned resume token. Consumed on successful start. */
    SgJobResume **resume;
    SgRecovery *recovery; /* optional; outlives the job */
    gint64 recovery_id;
} SgJobOptions;

/* Owns one writer thread. The network and context must share the same owner
 * thread and remain alive until the job is freed. No nested context iteration
 * or freeing the job inside callbacks. Strings are copied, user_data borrowed.
 * The async completion fires once, except when free is used for shutdown. */
SgDownloadJob *sg_download_job_start(
    SgNetwork *network, GMainContext *context,
    const SgJobOptions *options, GError **error);

/* Owner-thread shutdown. Aborts remaining work, joins writer, releases job.
 * Must precede sg_network_free(). Call outside all network/job callbacks.
 * An already successfully published file is not removed. */
void sg_download_job_free(SgDownloadJob *job);

/* Owner thread, outside callbacks. TRUE means the request was accepted;
 * completion is asynchronous. Once finalization starts, refuse interruption. */
gboolean sg_download_job_pause(SgDownloadJob *job);
gboolean sg_download_job_cancel(SgDownloadJob *job);

/* Take the retained prefix after PAUSED completion, outside callbacks.
 * A NULL token means the next attempt must restart from zero. */
SgJobResume *sg_download_job_take_resume(SgDownloadJob *job);
void sg_job_resume_free(SgJobResume *resume);
/* Release the token without unlinking its durable, journal-owned file. */
void sg_job_resume_release(SgJobResume *resume);
SgJobResume *sg_job_resume_from_record(const SgRecoveryRecord *record);
guint64 sg_job_resume_bytes(const SgJobResume *resume);
gint64 sg_job_resume_total(const SgJobResume *resume);

G_END_DECLS
#endif
