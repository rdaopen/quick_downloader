#ifndef SG_DOWNLOAD_JOB_H
#define SG_DOWNLOAD_JOB_H

#include <glib.h>
#include "swiftget/sg_network.h"

G_BEGIN_DECLS

typedef struct SgDownloadJob SgDownloadJob;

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

G_END_DECLS
#endif
