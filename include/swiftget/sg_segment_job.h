#ifndef SG_SEGMENT_JOB_H
#define SG_SEGMENT_JOB_H

#include "swiftget/sg_download_job.h"
#include "swiftget/sg_segment_plan.h"

G_BEGIN_DECLS

typedef struct SgSegmentJob SgSegmentJob;
typedef struct SgSegmentResume SgSegmentResume;

typedef struct {
    const gchar *url;
    const gchar *destination;
    guint max_parallel;      /* 2..8; bounded by libcurl connection limits too */
    guint max_retries;       /* additional attempts per segment; 0..10 */
    gint64 min_file_size;    /* 0 uses 8 MiB */
    glong timeout_ms;
    SgJobProgressFunc on_progress;
    SgJobDoneFunc on_done;
    gpointer user_data;
    SgSegmentResume **resume; /* owned token consumed on successful start */
    SgRecovery *recovery;     /* optional, borrowed */
    gint64 recovery_id;
} SgSegmentJobOptions;

/* Same context/owner-thread and callback contract as the single-stream job.
 * A result with restart_required=TRUE requests a clean single-stream fallback. */
SgSegmentJob *sg_segment_job_start(SgNetwork *network, GMainContext *context,
    const SgSegmentJobOptions *options, GError **error);
void sg_segment_job_free(SgSegmentJob *job);
gboolean sg_segment_job_pause(SgSegmentJob *job);
gboolean sg_segment_job_cancel(SgSegmentJob *job);
void sg_segment_job_counts(SgSegmentJob *job, guint *total, guint *completed, guint *retries);
SgSegmentResume *sg_segment_job_take_resume(SgSegmentJob *job);

SgSegmentResume *sg_segment_resume_from_record(const SgRecoveryRecord *record);
guint64 sg_segment_resume_bytes(const SgSegmentResume *resume);
gint64 sg_segment_resume_total(const SgSegmentResume *resume);
void sg_segment_resume_counts(const SgSegmentResume *resume, guint *total, guint *completed);
void sg_segment_resume_free(SgSegmentResume *resume);
void sg_segment_resume_release(SgSegmentResume *resume);

G_END_DECLS
#endif
