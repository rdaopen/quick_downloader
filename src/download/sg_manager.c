#define G_LOG_DOMAIN "SwiftGet-Manager"

#include "swiftget/sg_manager.h"
#include "swiftget/sg_download_job.h"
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
    sg_job_resume_free(e->resume);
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
        e->view.status, e->view.total_bytes, (gint64) e->view.downloaded_bytes,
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
    (void) persist(e);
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
destination_reserved(SgManager *m, const gchar *destination, const Entry *skip)
{
    for (guint i = 0; i < m->entries->len; i++) {
        Entry *e = g_ptr_array_index(m->entries, i);
        if (e != skip && !sg_manager_is_terminal(e->view.status) &&
            g_strcmp0(e->destination, destination) == 0) return TRUE;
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

static void
on_progress(const SgJobProgress *progress, gpointer data)
{
    Entry *e = data;
    e->view.downloaded_bytes = progress->written_bytes;
    e->view.total_bytes = progress->total_bytes;
    e->view.speed_bytes_sec = progress->speed_bytes_sec;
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
    e->outcome = result->outcome;
    e->retryable = result->retryable;
    e->restart_required = result->restart_required;
    e->done = TRUE;
    set_message(e, result->message);
    /* Do not free the job or mutate network from inside its callback. */
    schedule_pump(e->manager);
}

static void
reset_progress(Entry *e)
{
    e->view.downloaded_bytes = sg_job_resume_bytes(e->resume);
    e->view.total_bytes = sg_job_resume_total(e->resume);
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
    g_assert(e->done && e->job != NULL && m->active > 0);
    if (e->outcome == SG_JOB_PAUSED)
        e->resume = sg_download_job_take_resume(e->job);

    sg_download_job_free(e->job);
    e->job = NULL;
    m->active--;
    e->done = FALSE;

    switch (e->outcome) {
    case SG_JOB_COMPLETED:
        set_state(e, SG_DOWNLOAD_COMPLETED, "Download completed");
        break;
    case SG_JOB_PAUSED:
        if (!e->cancel_requested) {
            reset_progress(e);
            set_state(e, SG_DOWNLOAD_PAUSED,
                e->resume != NULL ? "Paused with validated prefix" : "Paused; will restart");
            break;
        }
        G_GNUC_FALLTHROUGH;
    case SG_JOB_CANCELLED:
        sg_job_resume_free(e->resume);
        e->resume = NULL;
        reset_progress(e);
        set_state(e, SG_DOWNLOAD_CANCELLED, "Download cancelled");
        break;
    case SG_JOB_FAILED:
    default:
        reset_progress(e);
        if (m->fault == NULL && !e->cancel_requested &&
            e->restart_required && !e->fresh_fallback_used) {
            e->fresh_fallback_used = TRUE;
            requeue(e, 0, "Incompatible resume; restarting from zero");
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
    SgJobOptions options = {
        .url = e->url, .destination = e->destination,
        .timeout_ms = m->options.timeout_ms,
        .on_progress = on_progress, .on_done = on_done,
        .user_data = e, .resume = &e->resume
    };
    GError *error = NULL;
    e->job = sg_download_job_start(m->network, m->context, &options, &error);
    if (e->job == NULL) {
        sg_job_resume_free(e->resume);
        e->resume = NULL;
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
            if (e->job != NULL && !e->done && !e->fault_stop_requested &&
                !e->cancel_requested) {
                e->fault_stop_requested = TRUE;
                if (sg_download_job_cancel(e->job)) e->cancel_requested = TRUE;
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

SgManager *
sg_manager_new(SgDatabase *database, SgNetwork *network,
               GMainContext *context, const SgManagerOptions *options,
               GError **error)
{
    SgManagerOptions defaults = { .max_active = 3, .max_retries = 2 };
    if (options == NULL) options = &defaults;
    if (database == NULL || network == NULL || options->max_active == 0 ||
        options->max_active > 16 || options->max_retries > 10 ||
        options->timeout_ms < 0) {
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
    m->entries = g_ptr_array_new_with_free_func(entry_free);
    g_queue_init(&m->queue);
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
    g_free(m->fault);
    g_main_context_unref(m->context);
    g_thread_unref(m->owner);
    g_free(m);
}

gint64
sg_manager_enqueue(SgManager *m, const gchar *url, const gchar *destination,
                   GError **error)
{
    if (!can_mutate(m, error, FALSE)) return 0;
    if (m->entries->len >= MAX_RECORDS || url == NULL || destination == NULL ||
        *destination == '\0') {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Queue limit reached or missing URL/output filename");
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
        sg_download_job_pause(e->job)) {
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

gboolean
sg_manager_cancel(SgManager *m, gint64 id, GError **error)
{
    Entry *e = find_for_mutation(m, id, error, TRUE);
    if (e == NULL) return FALSE;
    if (e->view.status == SG_DOWNLOAD_QUEUED || e->view.status == SG_DOWNLOAD_PAUSED) {
        g_queue_remove(&m->queue, e);
        sg_job_resume_free(e->resume);
        e->resume = NULL;
        reset_progress(e);
        set_state(e, SG_DOWNLOAD_CANCELLED, "Download cancelled");
        schedule_pump(m);
        return TRUE;
    }
    if (e->job != NULL && !e->done && !e->cancel_requested &&
        sg_download_job_cancel(e->job)) {
        e->cancel_requested = TRUE;
        set_message(e, "Cancelling; waiting for cleanup");
        notify(e);
        return TRUE;
    }
    if (e->done && e->outcome == SG_JOB_PAUSED) {
        e->cancel_requested = TRUE;
        return TRUE;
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
    e->view.retries = 0;
    e->fresh_fallback_used = FALSE;
    requeue(e, 0, "Manual retry queued");
    return TRUE;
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
