#define G_LOG_DOMAIN "SwiftGet-Manager"

#include "swiftget/sg_manager.h"
#include "swiftget/sg_platform_file.h"
#include "swiftget/sg_download_job.h"
#include "swiftget/sg_recovery.h"
#include "swiftget/sg_segment_job.h"
#include <gio/gio.h>

#define MAX_RECORDS 1024U
#define PERSIST_INTERVAL G_USEC_PER_SEC

typedef struct {
    SgManager *manager;
    SgManagerItem view;
    gchar *url;
    gchar *destination;
    gchar *message;
    SgDownloadJob *job;
    SgJobResume *resume;
    SgSegmentJob *seg_job;
    SgSegmentResume *seg_resume;
    gboolean force_single;
    gint64 due;
    gint64 last_persist;
    gboolean done;
    SgJobOutcome outcome;
    gboolean retryable;
    gboolean restart_required;
    gboolean cancel_requested;
    gboolean fresh_fallback_used;
    gboolean fault_stop_requested;
} Entry;

struct SgManager {
    SgDatabase *database;
    SgNetwork *network;
    SgRecovery *recovery;
    GMainContext *context;
    GThread *owner;
    SgManagerOptions options;
    GPtrArray *entries;
    GQueue queue;
    guint active;
    GSource *pump;
    GSource *wake;
    gchar *fault;
    gboolean closing;
    gboolean notifying;
};

static void schedule_pump(SgManager *m);

static void
dispose_source(GSource **source)
{
    if (*source == NULL) return;
    g_source_destroy(*source);
    g_source_unref(*source);
    *source = NULL;
}

static void
entry_free(gpointer data)
{
    Entry *e = data;
    sg_download_job_free(e->job);
    sg_segment_job_free(e->seg_job);
    if (e->manager->recovery != NULL) sg_job_resume_release(e->resume);
    else sg_job_resume_free(e->resume);
    if (e->manager->recovery != NULL) sg_segment_resume_release(e->seg_resume);
    else sg_segment_resume_free(e->seg_resume);
    g_free(e->url);
    g_free(e->destination);
    g_free(e->message);
    g_free(e);
}

static void
set_message(Entry *e, const gchar *message)
{
    gchar *copy = g_strdup(message);
    g_free(e->message);
    e->message = copy;
    e->view.message = copy;
}

static void
notify(Entry *e)
{
    SgManager *m = e->manager;
    if (m->options.on_event == NULL || m->closing) return;
    m->notifying = TRUE;
    m->options.on_event(&e->view, m->options.user_data);
    m->notifying = FALSE;
}

static void
set_fault(SgManager *m, const gchar *reason)
{
    if (m->fault != NULL) return;
    m->fault = g_strdup(reason != NULL ? reason : "SQLite persistence failed");
    schedule_pump(m);
}

static gboolean
persist(Entry *e)
{
    SgManager *m = e->manager;
    if (m->fault != NULL) return FALSE;
    if (e->view.downloaded_bytes > G_MAXINT64) {
        set_fault(m, "Download byte count exceeds SQLite integer range");
        return FALSE;
    }
    GError *error = NULL;
    gboolean ok = sg_repository_update_progress(m->database, e->view.id,
        (SgDownloadStatus) e->view.status, e->view.total_bytes, (gint64) e->view.downloaded_bytes,
        &error);
    if (!ok) set_fault(m, error != NULL ? error->message : "Progress update failed");
    g_clear_error(&error);
    e->last_persist = g_get_monotonic_time();
    return ok;
}

static void
set_state(Entry *e, gint status, const gchar *message)
{
    e->view.status = status;
    set_message(e, message);
    if (persist(e) && e->manager->recovery != NULL &&
        sg_manager_is_terminal(status)) {
        GError *error = NULL;
        if (!sg_recovery_forget(e->manager->recovery, e->view.id, &error))
            set_fault(e->manager, error != NULL ? error->message : "Cannot retire recovery record");
        g_clear_error(&error);
    }
    notify(e);
}

static gboolean
owner_ok(const SgManager *m)
{
    return m != NULL && m->owner == g_thread_self() && !m->closing;
}

static gboolean
can_mutate(SgManager *m, GError **error, gboolean allow_fault)
{
    if (!owner_ok(m) || m->notifying) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                            "Manager is unavailable or inside a callback");
        return FALSE;
    }
    if (!allow_fault && m->fault != NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, m->fault);
        return FALSE;
    }
    return TRUE;
}

gboolean
sg_manager_is_terminal(gint status)
{
    return status == SG_DOWNLOAD_COMPLETED || status == SG_DOWNLOAD_FAILED ||
           status == SG_DOWNLOAD_CANCELLED;
}

static Entry *
find_entry(SgManager *m, gint64 id)
{
    for (guint i = 0; i < m->entries->len; i++) {
        Entry *e = g_ptr_array_index(m->entries, i);
        if (e->view.id == id) return e;
    }
    return NULL;
}

static Entry *
find_for_mutation(SgManager *m, gint64 id, GError **error, gboolean allow_fault)
{
    if (!can_mutate(m, error, allow_fault)) return NULL;
    Entry *e = find_entry(m, id);
    if (e == NULL) g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                       "Unknown download ID");
    return e;
}

static gboolean
same_destination(const gchar *a, const gchar *b)
{
#ifdef G_OS_WIN32
    /* Conservative reservation on normally case-insensitive Windows volumes.
     * Publication remains the authoritative no-overwrite guard. */
    gchar *x = g_utf8_casefold(a, -1);
    gchar *y = g_utf8_casefold(b, -1);
    for (gchar *q = x; *q != '\0'; q++) if (*q == '/') *q = '\\';
    for (gchar *q = y; *q != '\0'; q++) if (*q == '/') *q = '\\';
    gboolean equal = g_strcmp0(x, y) == 0;
    g_free(x); g_free(y);
    return equal;
#else
    return g_strcmp0(a, b) == 0;
#endif
}

static gboolean
destination_reserved(SgManager *m, const gchar *destination, const Entry *skip)
{
    for (guint i = 0; i < m->entries->len; i++) {
        Entry *e = g_ptr_array_index(m->entries, i);
        if (e != skip && !sg_manager_is_terminal(e->view.status) &&
            same_destination(e->destination, destination)) return TRUE;
    }
    return FALSE;
}

static gboolean
invalid_transition(GError **error)
{
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                        "Operation is not allowed in the current state");
    return FALSE;
}

static gboolean
entry_has_job(const Entry *e)
{
    return e->job != NULL || e->seg_job != NULL;
}

static gboolean
entry_pause(Entry *e)
{
    if (e->seg_job != NULL) return sg_segment_job_pause(e->seg_job);
    return e->job != NULL && sg_download_job_pause(e->job);
}

static gboolean
entry_cancel(Entry *e)
{
    if (e->seg_job != NULL) return sg_segment_job_cancel(e->seg_job);
    return e->job != NULL && sg_download_job_cancel(e->job);
}

static void
update_segment_counts(Entry *e)
{
    if (e->seg_job != NULL)
        sg_segment_job_counts(e->seg_job, &e->view.segments_total,
                              &e->view.segments_completed, &e->view.segment_retries);
}

static void
on_progress(const SgJobProgress *progress, gpointer data)
{
    Entry *e = data;
    e->view.downloaded_bytes = progress->written_bytes;
    e->view.total_bytes = progress->total_bytes;
    e->view.speed_bytes_sec = progress->speed_bytes_sec;
    update_segment_counts(e);
    if (g_get_monotonic_time() - e->last_persist >= PERSIST_INTERVAL)
        (void) persist(e);
    notify(e);
}

static void
on_done(const SgJobResult *result, gpointer data)
{
    Entry *e = data;
    e->view.downloaded_bytes = result->written_bytes;
    e->view.total_bytes = result->total_bytes;
    e->view.speed_bytes_sec = 0;
    update_segment_counts(e);
    e->outcome = result->outcome;
    e->retryable = result->retryable;
    e->restart_required = result->restart_required;
    e->done = TRUE;
    if (result->recovery_failed) set_fault(e->manager, result->message);
    set_message(e, result->message);
    /* Do not free the job or mutate network from inside its callback. */
    schedule_pump(e->manager);
}

static void
reset_progress(Entry *e)
{
    if (e->seg_resume != NULL) {
        e->view.downloaded_bytes = sg_segment_resume_bytes(e->seg_resume);
        e->view.total_bytes = sg_segment_resume_total(e->seg_resume);
    } else {
        e->view.downloaded_bytes = sg_job_resume_bytes(e->resume);
        e->view.total_bytes = sg_job_resume_total(e->resume);
    }
    sg_segment_resume_counts(e->seg_resume, &e->view.segments_total, &e->view.segments_completed);
    e->view.segment_retries = 0;
    e->view.speed_bytes_sec = 0;
}

static void
requeue(Entry *e, gint64 due, const gchar *message)
{
    e->due = due;
    e->done = FALSE;
    e->cancel_requested = FALSE;
    e->fault_stop_requested = FALSE;
    reset_progress(e);
    g_queue_push_tail(&e->manager->queue, e);
    set_state(e, SG_DOWNLOAD_QUEUED, message);
    schedule_pump(e->manager);
}

static void
finalize_entry(Entry *e)
{
    SgManager *m = e->manager;
    g_assert(e->done && entry_has_job(e) && m->active > 0);
    gboolean segmented = e->seg_job != NULL;
    if (e->outcome == SG_JOB_PAUSED) {
        if (segmented) e->seg_resume = sg_segment_job_take_resume(e->seg_job);
        else e->resume = sg_download_job_take_resume(e->job);
    }

    sg_download_job_free(e->job);
    sg_segment_job_free(e->seg_job);
    e->job = NULL;
    e->seg_job = NULL;
    m->active--;
    e->done = FALSE;

    switch (e->outcome) {
    case SG_JOB_COMPLETED:
        set_state(e, SG_DOWNLOAD_COMPLETED, segmented ? "Segmented download completed" : "Download completed");
        break;
    case SG_JOB_PAUSED:
        if (!e->cancel_requested) {
            reset_progress(e);
            set_state(e, SG_DOWNLOAD_PAUSED,
                e->seg_resume != NULL ? "Paused with completed segments" :
                e->resume != NULL ? "Paused with validated prefix" : "Paused; will restart");
            break;
        }
        G_GNUC_FALLTHROUGH;
    case SG_JOB_CANCELLED:
        sg_job_resume_free(e->resume);
        e->resume = NULL;
        sg_segment_resume_free(e->seg_resume);
        e->seg_resume = NULL;
        reset_progress(e);
        set_state(e, SG_DOWNLOAD_CANCELLED, "Download cancelled");
        break;
    case SG_JOB_FAILED:
    default:
        reset_progress(e);
        if (m->fault == NULL && !e->cancel_requested &&
            e->restart_required && (segmented || !e->fresh_fallback_used)) {
            e->fresh_fallback_used = TRUE;
            e->force_single = TRUE;
            requeue(e, 0, segmented ? "Range mode unavailable; falling back to single stream"
                                   : "Incompatible resume; restarting from zero");
        } else if (m->fault == NULL && !e->cancel_requested && e->retryable &&
                   e->view.retries < m->options.max_retries) {
            guint delay = MIN(30U, 1U << MIN(e->view.retries, 5U));
            e->view.retries++;
            requeue(e, g_get_monotonic_time() + (gint64) delay * G_USEC_PER_SEC,
                    "Temporary failure; retry scheduled");
        } else {
            set_state(e, SG_DOWNLOAD_FAILED, e->message);
        }
        break;
    }
}

static gboolean
wake_cb(gpointer data)
{
    SgManager *m = data;
    GSource *fired = m->wake;
    m->wake = NULL;
    if (fired != NULL) g_source_unref(fired);
    schedule_pump(m);
    return G_SOURCE_REMOVE;
}

static void
arm_wake(SgManager *m, gint64 due)
{
    dispose_source(&m->wake);
    if (due <= 0) return;
    gint64 remaining = MAX((gint64) 1, due - g_get_monotonic_time());
    guint ms = (guint) MIN((gint64) G_MAXUINT, (remaining + 999) / 1000);
    m->wake = g_timeout_source_new(ms);
    g_source_set_callback(m->wake, wake_cb, m, NULL);
    g_source_attach(m->wake, m->context);
}

static void
start_entry(Entry *e)
{
    SgManager *m = e->manager;
    set_state(e, SG_DOWNLOAD_PREPARING, "Preparing download");
    if (m->fault != NULL) return;
    GError *error = NULL;
    gboolean use_segments = m->options.max_segments >= 2 && !e->force_single &&
        e->resume == NULL;
    if (use_segments) {
        SgSegmentJobOptions options = {
            .url = e->url, .destination = e->destination,
            .timeout_ms = m->options.timeout_ms,
            .max_parallel = m->options.max_segments,
            .max_retries = m->options.max_retries,
            .min_file_size = m->options.segment_min_file_size,
            .on_progress = on_progress, .on_done = on_done,
            .user_data = e, .resume = &e->seg_resume,
            .recovery = m->recovery, .recovery_id = e->view.id
        };
        e->seg_job = sg_segment_job_start(m->network, m->context, &options, &error);
    } else {
        SgJobOptions options = {
            .url = e->url, .destination = e->destination,
            .timeout_ms = m->options.timeout_ms,
            .on_progress = on_progress, .on_done = on_done,
            .user_data = e, .resume = &e->resume,
            .recovery = m->recovery, .recovery_id = e->view.id
        };
        e->job = sg_download_job_start(m->network, m->context, &options, &error);
    }
    if (!entry_has_job(e)) {
        sg_job_resume_free(e->resume);
        e->resume = NULL;
        sg_segment_resume_free(e->seg_resume);
        e->seg_resume = NULL;
        reset_progress(e);
        set_state(e, SG_DOWNLOAD_FAILED, error != NULL ? error->message : "Cannot start job");
        g_clear_error(&error);
        return;
    }
    m->active++;
    set_state(e, SG_DOWNLOAD_DOWNLOADING, "Downloading");
}

static gboolean
pump_cb(gpointer data)
{
    SgManager *m = data;
    GSource *fired = m->pump;
    m->pump = NULL;
    if (fired != NULL) g_source_unref(fired);
    dispose_source(&m->wake);
    if (m->closing) return G_SOURCE_REMOVE;

    for (guint i = 0; i < m->entries->len; i++) {
        Entry *e = g_ptr_array_index(m->entries, i);
        if (e->done) finalize_entry(e);
    }
    if (m->fault != NULL) {
        /* Never admit further network activity if SQLite has failed. */
        for (guint i = 0; i < m->entries->len; i++) {
            Entry *e = g_ptr_array_index(m->entries, i);
            if (entry_has_job(e) && !e->done && !e->fault_stop_requested &&
                !e->cancel_requested) {
                e->fault_stop_requested = TRUE;
                if (entry_cancel(e)) e->cancel_requested = TRUE;
            }
        }
        return G_SOURCE_REMOVE;
    }

    while (m->active < m->options.max_active && m->fault == NULL) {
        GList *selected = NULL;
        gint64 next_due = 0;
        gint64 now = g_get_monotonic_time();
        for (GList *i = m->queue.head; i != NULL; i = i->next) {
            Entry *e = i->data;
            if (e->due <= now) { selected = i; break; }
            if (next_due == 0 || e->due < next_due) next_due = e->due;
        }
        if (selected == NULL) {
            arm_wake(m, next_due);
            break;
        }
        Entry *e = selected->data;
        g_queue_delete_link(&m->queue, selected);
        start_entry(e);
    }
    return G_SOURCE_REMOVE;
}

static void
schedule_pump(SgManager *m)
{
    if (m->closing || m->pump != NULL) return;
    m->pump = g_idle_source_new();
    g_source_set_priority(m->pump, G_PRIORITY_DEFAULT);
    g_source_set_callback(m->pump, pump_cb, m, NULL);
    g_source_attach(m->pump, m->context);
}

/* Recovery transactions use the same database file and history ID.
 * The M2 history remains authoritative for status; the journal alone
 * determines which byte prefix is durable. */
static gboolean
track_entry(SgManager *m, gint64 id, const gchar *url, const gchar *destination,
            GError **error)
{
    if (m->recovery == NULL) return TRUE;
    GError *local = NULL;
    if (!sg_recovery_track(m->recovery, id, url, destination, &local)) {
        set_fault(m, local != NULL ? local->message : "Cannot track recovery row");
        g_propagate_error(error, local);
        return FALSE;
    }
    return TRUE;
}

static gboolean
restore_terminal(SgManager *m, const SgRecoveryRecord *r, gint status,
                 gint64 total, gint64 bytes, GError **error)
{
    if (!sg_repository_update_progress(m->database, r->id,
            (SgDownloadStatus) status, total, bytes, error) ||
        !sg_recovery_forget(m->recovery, r->id, error)) return FALSE;
    Entry *e = g_new0(Entry, 1);
    e->manager = m;
    e->url = g_strdup(r->url != NULL ? r->url : "");
    e->destination = g_strdup(r->destination != NULL ? r->destination : "");
    e->view.id = r->id;
    e->view.url = e->url;
    e->view.destination = e->destination;
    e->view.status = status;
    e->view.total_bytes = total;
    e->view.downloaded_bytes = (guint64) bytes;
    set_message(e, status == SG_DOWNLOAD_COMPLETED ? "Recovered completed publication" :
        status == SG_DOWNLOAD_CANCELLED ? "Recovered cancellation" : "Recovery rejected inconsistent destination");
    g_ptr_array_add(m->entries, e);
    return TRUE;
}

static gboolean
restore_entries(SgManager *m, GError **error)
{
    GPtrArray *records = sg_recovery_load(m->recovery, error);
    if (records == NULL) return FALSE;
    gboolean ok = TRUE;
    for (guint i = 0; ok && i < records->len; i++) {
        SgRecoveryRecord *r = g_ptr_array_index(records, i);
        if (sg_manager_is_terminal(r->status)) {
            /* Crash between durable history commit and journal retirement. */
            sg_recovery_discard_partial(r);
            ok = sg_recovery_forget(m->recovery, r->id, error);
            continue;
        }
        if (r->destination == NULL || r->url == NULL ||
            !g_path_is_absolute(r->destination) || !sg_file_valid_destination(r->destination) || r->id <= 0) {
            /* Do not manufacture a destination or touch unidentifiable files. */
            ok = restore_terminal(m, r, SG_DOWNLOAD_FAILED, -1, 0, error);
            continue;
        }
        if (r->cancel_intent) {
            sg_recovery_discard_partial(r);
            ok = restore_terminal(m, r, SG_DOWNLOAD_CANCELLED, -1, 0, error);
            continue;
        }
        GError *publication_error = NULL;
        if (sg_recovery_reconcile_publication(r, &publication_error)) {
            ok = restore_terminal(m, r, SG_DOWNLOAD_COMPLETED,
                                  r->total, (gint64) r->bytes, error);
            continue;
        }
        if (publication_error != NULL) {
            g_propagate_error(error, publication_error);
            ok = FALSE;
            break;
        }
        gchar *destination = g_canonicalize_filename(r->destination, NULL);
        if (destination_reserved(m, destination, NULL) ||
            g_file_test(destination, G_FILE_TEST_EXISTS) ||
            g_file_test(destination, G_FILE_TEST_IS_SYMLINK)) {
            sg_recovery_discard_partial(r);
            ok = restore_terminal(m, r, SG_DOWNLOAD_FAILED, -1, 0, error);
            g_free(destination);
            continue;
        }
        if (!track_entry(m, r->id, r->url, destination, error)) {
            g_free(destination);
            ok = FALSE;
            break;
        }
        SgSegmentResume *seg_resume = m->options.max_segments >= 2 ?
            sg_segment_resume_from_record(r) : NULL;
        SgJobResume *resume = seg_resume == NULL ? sg_job_resume_from_record(r) : NULL;
        if (resume == NULL && seg_resume == NULL) {
            sg_recovery_discard_partial(r);
            if (!sg_recovery_clear_checkpoint(m->recovery, r->id, error)) {
                g_free(destination);
                ok = FALSE;
                break;
            }
        }
        Entry *e = g_new0(Entry, 1);
        e->manager = m;
        e->url = g_strdup(r->url);
        e->destination = destination;
        e->resume = resume;
        e->seg_resume = seg_resume;
        e->force_single = resume != NULL;
        e->view.id = r->id;
        e->view.url = e->url;
        e->view.destination = e->destination;
        reset_progress(e);
        gboolean paused = r->status == SG_DOWNLOAD_PAUSED || r->status == SG_DOWNLOAD_PAUSING;
        e->view.status = paused ? SG_DOWNLOAD_PAUSED : SG_DOWNLOAD_QUEUED;
        set_message(e, seg_resume != NULL ? "Recovered completed segments" :
            resume != NULL ? "Recovered durable prefix" : "Recovered; restart from zero");
        g_ptr_array_add(m->entries, e);
        if (!persist(e)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                m->fault != NULL ? m->fault : "Cannot persist recovered row");
            ok = FALSE;
            break;
        }
        if (!paused) g_queue_push_tail(&m->queue, e);
    }
    g_ptr_array_unref(records);
    return ok;
}

SgManager *
sg_manager_new(SgDatabase *database, SgNetwork *network,
               GMainContext *context, const SgManagerOptions *options,
               GError **error)
{
    SgManagerOptions defaults = { .max_active = 3, .max_retries = 2, .max_segments = 4 };
    if (options == NULL) options = &defaults;
    if (database == NULL || network == NULL || options->max_active == 0 ||
        options->max_active > 16 || options->max_retries > 10 ||
        options->timeout_ms < 0 || options->max_segments > SG_SEGMENTS_MAX ||
        options->segment_min_file_size < 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Database, network and valid manager limits required");
        return NULL;
    }
    SgManager *m = g_new0(SgManager, 1);
    m->database = database;
    m->network = network;
    m->context = context != NULL ? g_main_context_ref(context)
                                 : g_main_context_ref_thread_default();
    m->owner = g_thread_ref(g_thread_self());
    m->options = *options;
    m->options.recovery_path = NULL; /* only used during construction */
    m->entries = g_ptr_array_new_with_free_func(entry_free);
    g_queue_init(&m->queue);
    if (options->recovery_path != NULL) {
        m->recovery = sg_recovery_open(options->recovery_path, error);
        if (m->recovery == NULL || !restore_entries(m, error)) {
            sg_manager_free(m);
            return NULL;
        }
        if (!g_queue_is_empty(&m->queue)) schedule_pump(m);
    }
    return m;
}

void
sg_manager_free(SgManager *m)
{
    if (m == NULL) return;
    g_return_if_fail(owner_ok(m) && !m->notifying);
    m->closing = TRUE;
    dispose_source(&m->pump);
    dispose_source(&m->wake);
    g_queue_clear(&m->queue);
    g_ptr_array_unref(m->entries);
    sg_recovery_close(m->recovery);
    g_free(m->fault);
    g_main_context_unref(m->context);
    g_thread_unref(m->owner);
    g_free(m);
}

void
sg_manager_set_event_callback(SgManager *m, SgManagerEventFunc callback,
                              gpointer user_data)
{
    g_return_if_fail(owner_ok(m) && !m->notifying);
    m->options.on_event = callback;
    m->options.user_data = callback != NULL ? user_data : NULL;
}

gint64
sg_manager_enqueue(SgManager *m, const gchar *url, const gchar *destination,
                   GError **error)
{
    if (!can_mutate(m, error, FALSE)) return 0;
    if (m->entries->len >= MAX_RECORDS || url == NULL || destination == NULL ||
        !sg_file_valid_destination(destination)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Queue limit reached or invalid URL/output filename");
        return 0;
    }
    GUri *uri = g_uri_parse(url, G_URI_FLAGS_NONE, error);
    if (uri == NULL) return 0;
    const gchar *scheme = g_uri_get_scheme(uri);
    const gchar *host = g_uri_get_host(uri);
    gboolean valid = scheme != NULL && host != NULL && *host != '\0' &&
        g_uri_get_userinfo(uri) == NULL &&
        (g_ascii_strcasecmp(scheme, "http") == 0 || g_ascii_strcasecmp(scheme, "https") == 0);
    g_uri_unref(uri);
    if (!valid) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "An HTTP(S) URL with a host and no userinfo is required");
        return 0;
    }
    gchar *path = g_canonicalize_filename(destination, NULL);
    if (!sg_file_valid_destination(path)) {
        g_free(path);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid destination filename");
        return 0;
    }
    if (destination_reserved(m, path, NULL)) {
        g_free(path);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                            "Destination is reserved by another download");
        return 0;
    }
    gchar *filename = g_path_get_basename(path);
    gchar *directory = g_path_get_dirname(path);
    gint64 id = sg_repository_insert(m->database, url, filename, directory, error);
    g_free(filename);
    g_free(directory);
    if (id <= 0) {
        g_free(path);
        set_fault(m, "Cannot persist new download");
        return 0;
    }

    if (!track_entry(m, id, url, path, error)) {
        g_free(path);
        return 0;
    }
    Entry *e = g_new0(Entry, 1);
    e->manager = m;
    e->url = g_strdup(url);
    e->destination = path;
    e->view.id = id;
    e->view.url = e->url;
    e->view.destination = e->destination;
    g_ptr_array_add(m->entries, e);
    requeue(e, 0, "Queued");
    return id;
}

gboolean
sg_manager_pause(SgManager *m, gint64 id, GError **error)
{
    Entry *e = find_for_mutation(m, id, error, FALSE);
    if (e == NULL) return FALSE;
    if (e->view.status == SG_DOWNLOAD_QUEUED) {
        g_queue_remove(&m->queue, e);
        set_state(e, SG_DOWNLOAD_PAUSED, "Paused");
        schedule_pump(m);
        return TRUE;
    }
    if (e->view.status == SG_DOWNLOAD_DOWNLOADING && !e->done &&
        entry_pause(e)) {
        set_state(e, SG_DOWNLOAD_PAUSING, "Pausing and draining file writes");
        return TRUE;
    }
    return invalid_transition(error);
}

gboolean
sg_manager_resume(SgManager *m, gint64 id, GError **error)
{
    Entry *e = find_for_mutation(m, id, error, FALSE);
    if (e == NULL) return FALSE;
    if (e->view.status != SG_DOWNLOAD_PAUSED) return invalid_transition(error);
    e->fresh_fallback_used = FALSE;
    requeue(e, 0, "Resume queued");
    return TRUE;
}

static gboolean
record_cancel(Entry *e, GError **error)
{
    SgManager *m = e->manager;
    if (m->recovery == NULL) return TRUE;
    GError *local = NULL;
    if (!sg_recovery_set_cancel_intent(m->recovery, e->view.id, &local)) {
        set_fault(m, local != NULL ? local->message : "Cannot persist cancellation");
        g_propagate_error(error, local);
        return FALSE;
    }
    return TRUE;
}

gboolean
sg_manager_cancel(SgManager *m, gint64 id, GError **error)
{
    Entry *e = find_for_mutation(m, id, error, TRUE);
    if (e == NULL) return FALSE;
    if (e->view.status == SG_DOWNLOAD_QUEUED || e->view.status == SG_DOWNLOAD_PAUSED) {
        if (!record_cancel(e, error)) return FALSE;
        g_queue_remove(&m->queue, e);
        sg_job_resume_free(e->resume);
        e->resume = NULL;
        sg_segment_resume_free(e->seg_resume);
        e->seg_resume = NULL;
        reset_progress(e);
        set_state(e, SG_DOWNLOAD_CANCELLED, "Download cancelled");
        schedule_pump(m);
        return TRUE;
    }
    if (entry_has_job(e) && !e->done && !e->cancel_requested &&
        entry_cancel(e)) {
        e->cancel_requested = TRUE;
        if (!record_cancel(e, error)) return FALSE;
        set_message(e, "Cancelling; waiting for cleanup");
        notify(e);
        return TRUE;
    }
    if (e->done && e->outcome == SG_JOB_PAUSED) {
        e->cancel_requested = TRUE;
        return record_cancel(e, error);
    }
    return invalid_transition(error);
}

gboolean
sg_manager_retry(SgManager *m, gint64 id, GError **error)
{
    Entry *e = find_for_mutation(m, id, error, FALSE);
    if (e == NULL) return FALSE;
    if (e->view.status != SG_DOWNLOAD_FAILED ||
        destination_reserved(m, e->destination, e)) return invalid_transition(error);
    if (!track_entry(m, e->view.id, e->url, e->destination, error)) return FALSE;
    e->view.retries = 0;
    e->fresh_fallback_used = FALSE;
    e->force_single = FALSE;
    requeue(e, 0, "Manual retry queued");
    return TRUE;
}

gboolean
sg_manager_remove(SgManager *m, gint64 id, GError **error)
{
    Entry *e = find_for_mutation(m, id, error, FALSE);
    if (e == NULL) return FALSE;
    if (!sg_manager_is_terminal(e->view.status) || entry_has_job(e) ||
        e->resume != NULL || e->seg_resume != NULL ||
        g_queue_find(&m->queue, e) != NULL)
        return invalid_transition(error);
    /* Terminal persistence already retired the M6/M7 journal. Never touch
     * the destination or call the repository while a writer is alive. */
    if (!sg_repository_delete(m->database, id, error)) return FALSE;
    return g_ptr_array_remove(m->entries, e);
}

gboolean
sg_manager_get(SgManager *m, gint64 id, SgManagerItem *out)
{
    g_return_val_if_fail(owner_ok(m) && out != NULL, FALSE);
    Entry *e = find_entry(m, id);
    if (e == NULL) return FALSE;
    *out = e->view;
    return TRUE;
}

guint
sg_manager_active_count(const SgManager *m)
{
    g_return_val_if_fail(owner_ok(m), 0);
    return m->active;
}

const gchar *
sg_manager_fault(const SgManager *m)
{
    g_return_val_if_fail(owner_ok(m), NULL);
    return m->fault;
}

GArray *
sg_manager_list_ids(SgManager *m)
{
    g_return_val_if_fail(owner_ok(m), NULL);
    GArray *ids = g_array_sized_new(FALSE, FALSE, sizeof(gint64), m->entries->len);
    for (guint i = 0; i < m->entries->len; i++) {
        Entry *e = g_ptr_array_index(m->entries, i);
        g_array_append_val(ids, e->view.id);
    }
    return ids;
}
