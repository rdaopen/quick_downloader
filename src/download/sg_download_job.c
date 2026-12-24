#define G_LOG_DOMAIN "SwiftGet-Download"
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "swiftget/sg_download_job.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>

#ifdef G_OS_WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#define SG_BUFFER_LIMIT ((gsize) 2 * 1024 * 1024)
#define SG_CHUNK_LIMIT 128U

struct SgDownloadJob {
    /* Owner-thread fields */
    SgNetwork *network;
    GMainContext *context;
    GThread *owner;
    GThread *writer;
    GSource *events;
    GSource *progress_timer;
    SgTransferId transfer_id;
    gchar *url;
    gchar *destination;
    glong timeout_ms;
    SgJobProgressFunc on_progress;
    SgJobDoneFunc on_done;
    gpointer user_data;
    gboolean network_started;
    gboolean closing;
    gboolean notifying;
    gboolean delivered;
    guint64 last_written;
    gint64 last_tick;

    /* Cross-thread notification */
    gint pending_event;

    /* Protected by lock */
    GMutex lock;
    GCond changed;
    GQueue queue;
    gsize buffered;        /* queued + currently being written */
    guint chunks;          /* queued + currently being written */
    gsize peak_buffered;
    gsize paused_needed;
    guint64 pause_count;
    guint64 written;
    gint64 total;
    guint64 expected_received;
    gboolean ready;
    gboolean network_done;
    gboolean stop;
    gboolean writer_done;
    gboolean success;
    gchar *failure;
};

typedef struct {
    GSource source;
    SgDownloadJob *job;
} JobSource;

static void
notify_owner(SgDownloadJob *job)
{
    g_atomic_int_set(&job->pending_event, 1);
    g_main_context_wakeup(job->context);
}

static gboolean
source_prepare(GSource *source, gint *timeout)
{
    JobSource *event = (JobSource *) source;
    *timeout = -1;
    return g_atomic_int_get(&event->job->pending_event) != 0;
}

static gboolean
source_check(GSource *source)
{
    JobSource *event = (JobSource *) source;
    return g_atomic_int_get(&event->job->pending_event) != 0;
}

static gboolean
source_dispatch(GSource *source, GSourceFunc callback, gpointer data)
{
    (void) source;
    return callback != NULL ? callback(data) : G_SOURCE_REMOVE;
}

static GSourceFuncs source_functions = {
    .prepare = source_prepare,
    .check = source_check,
    .dispatch = source_dispatch
};

/* Must hold the mutex. Preserve the first cause, not secondary failures. */
static void
fail_locked(SgDownloadJob *job, const gchar *message)
{
    if (job->failure == NULL) {
        job->failure = g_strdup(message != NULL ? message : "Download failed");
    }
    job->stop = TRUE;
    g_cond_signal(&job->changed);
}

static void
fail_job(SgDownloadJob *job, const gchar *message)
{
    g_mutex_lock(&job->lock);
    fail_locked(job, message);
    g_mutex_unlock(&job->lock);
    notify_owner(job);
}

static void
fail_errno(SgDownloadJob *job, const gchar *operation)
{
    gint saved_errno = errno;
    gchar *message = g_strdup_printf("%s: %s", operation, g_strerror(saved_errno));
    fail_job(job, message);
    g_free(message);
}

/* One worker owns the file descriptor. Retry interrupted or short writes. */
static gboolean
write_all(gint fd, GBytes *bytes, SgDownloadJob *job)
{
    gsize length;
    const guint8 *data = g_bytes_get_data(bytes, &length);
    gsize offset = 0;
    while (offset < length) {
#ifdef G_OS_WIN32
        int amount = _write(fd, data + offset, (unsigned int) (length - offset));
#else
        ssize_t amount = write(fd, data + offset, length - offset);
#endif
        if (amount < 0 && errno == EINTR) {
            continue;
        }
        if (amount <= 0) {
            if (amount == 0) {
                errno = EIO;
            }
            fail_errno(job, "Cannot write partial file");
            return FALSE;
        }
        offset += (gsize) amount;
        g_mutex_lock(&job->lock);
        job->written += (guint64) amount;
        gboolean stopped = job->stop;
        g_mutex_unlock(&job->lock);
        if (stopped) {
            return FALSE;
        }
    }
    return TRUE;
}

static gboolean
sync_file(gint fd, SgDownloadJob *job)
{
    gint result;
    do {
#ifdef G_OS_WIN32
        result = _commit(fd);
#else
        result = fsync(fd);
#endif
    } while (result != 0 && errno == EINTR);

    if (result != 0) {
        fail_errno(job, "Cannot synchronize partial file");
        return FALSE;
    }
    return TRUE;
}

static gboolean
publish_file(SgDownloadJob *job, const gchar *partial)
{
#ifdef G_OS_WIN32
    GFile *from = g_file_new_for_path(partial);
    GFile *to = g_file_new_for_path(job->destination);
    GError *error = NULL;
    gboolean success = g_file_move(from, to, G_FILE_COPY_NO_FALLBACK_FOR_MOVE,
                                   NULL, NULL, NULL, &error);
    if (!success) {
        fail_job(job, error != NULL ? error->message : "Cannot publish file");
    }
    g_clear_error(&error);
    g_object_unref(from);
    g_object_unref(to);
    return success;
#else
    /* Same-directory hard link publishes the complete file without replacing
     * any existing destination, including one created during the transfer.
     * Fail closed on filesystems lacking hard links. */
    if (link(partial, job->destination) != 0) {
        fail_errno(job, "Cannot publish file (destination may already exist)");
        return FALSE;
    }
    return TRUE;
#endif
}

static gpointer
writer_main(gpointer data)
{
    SgDownloadJob *job = data;
    gboolean published = FALSE;
    gboolean owns_partial = FALSE;
    gint fd = -1;

    gchar *directory = g_path_get_dirname(job->destination);
    gchar *partial = g_build_filename(directory, ".swiftget-part-XXXXXX", NULL);
    g_free(directory);

    /* Preflight improves UX; atomic no-overwrite publication remains decisive. */
    if (g_file_test(job->destination, G_FILE_TEST_EXISTS) ||
        g_file_test(job->destination, G_FILE_TEST_IS_SYMLINK)) {
        fail_job(job, "Destination already exists; choose a different filename");
        goto finished;
    }

    gint flags = O_WRONLY;
#ifdef G_OS_WIN32
    flags |= O_BINARY;
#endif
    fd = g_mkstemp_full(partial, flags, 0600);
    if (fd == -1) {
        fail_errno(job, "Cannot create partial file");
        goto finished;
    }
    owns_partial = TRUE;

    g_mutex_lock(&job->lock);
    job->ready = TRUE;
    g_mutex_unlock(&job->lock);
    notify_owner(job);

    for (;;) {
        g_mutex_lock(&job->lock);
        while (g_queue_is_empty(&job->queue) && !job->stop && !job->network_done) {
            g_cond_wait(&job->changed, &job->lock);
        }

        if (job->stop) {
            g_mutex_unlock(&job->lock);
            break;
        }

        if (g_queue_is_empty(&job->queue) && job->network_done) {
            gboolean correct = job->written == job->expected_received;
            if (!correct) {
                fail_locked(job, "Written byte count differs from received byte count");
            }
            g_mutex_unlock(&job->lock);
            if (!correct || !sync_file(fd, job)) {
                break;
            }

            GError *close_error = NULL;
            gboolean closed = g_close(fd, &close_error);
            fd = -1;
            if (!closed) {
                fail_job(job, close_error != NULL
                    ? close_error->message : "Cannot close partial file");
                g_clear_error(&close_error);
                break;
            }

            g_mutex_lock(&job->lock);
            gboolean stopped = job->stop;
            g_mutex_unlock(&job->lock);
            if (!stopped) {
                published = publish_file(job, partial);
#ifdef G_OS_WIN32
                if (published) {
                    owns_partial = FALSE; /* move consumed the partial */
                }
#endif
            }
            break;
        }

        GBytes *bytes = g_queue_pop_head(&job->queue);
        gsize length = g_bytes_get_size(bytes);
        g_mutex_unlock(&job->lock);

        gboolean wrote = write_all(fd, bytes, job);
        g_bytes_unref(bytes);

        g_mutex_lock(&job->lock);
        job->buffered -= length;
        job->chunks--;
        gboolean resume_ready = job->paused_needed > 0 &&
            job->paused_needed <= SG_BUFFER_LIMIT - job->buffered &&
            job->chunks < SG_CHUNK_LIMIT;
        g_mutex_unlock(&job->lock);
        if (resume_ready) {
            notify_owner(job);
        }
        if (!wrote) {
            break;
        }
    }

finished:
    if (fd != -1) {
        (void) g_close(fd, NULL);
    }
    if (owns_partial && g_unlink(partial) != 0) {
        /* A failed unlink after successful publication leaves a complete file
         * plus a temporary name. Never remove the final destination. */
        g_warning("Could not remove temporary download: %s", g_strerror(errno));
    }
    g_free(partial);

    g_mutex_lock(&job->lock);
    while (!g_queue_is_empty(&job->queue)) {
        g_bytes_unref(g_queue_pop_head(&job->queue));
    }
    job->buffered = 0;
    job->chunks = 0;
    if (!published && job->failure == NULL) {
        fail_locked(job, "Download stopped before finalization");
    }
    job->success = published;
    job->writer_done = TRUE;
    g_mutex_unlock(&job->lock);
    notify_owner(job);
    return NULL;
}

static gboolean
on_headers(SgTransferId id, const SgNetworkResponse *response, gpointer data)
{
    (void) id;
    SgDownloadJob *job = data;
    g_mutex_lock(&job->lock);
    gboolean allowed = response->http_status == 200 &&
        response->identity_encoding && !response->has_content_range;
    if (!allowed) {
        fail_locked(job, "Expected a complete HTTP 200 identity-encoded response");
    } else {
        job->total = response->content_length;
    }
    g_mutex_unlock(&job->lock);
    return allowed;
}

static SgChunkAction
on_chunk(SgTransferId id, const guint8 *data, gsize length, gpointer user_data)
{
    (void) id;
    SgDownloadJob *job = user_data;
    g_mutex_lock(&job->lock);

    if (job->stop || length > SG_BUFFER_LIMIT) {
        if (!job->stop) {
            fail_locked(job, "Response chunk exceeds writer buffer limit");
        }
        g_mutex_unlock(&job->lock);
        return SG_CHUNK_ABORT;
    }

    if (length > SG_BUFFER_LIMIT - job->buffered ||
        job->chunks >= SG_CHUNK_LIMIT) {
        job->paused_needed = length;
        job->pause_count++;
        g_mutex_unlock(&job->lock);
        /* Crucial: do not copy or count any of this chunk. libcurl replays it. */
        return SG_CHUNK_PAUSE;
    }

    g_queue_push_tail(&job->queue, g_bytes_new(data, length));
    job->buffered += length;
    job->chunks++;
    job->peak_buffered = MAX(job->peak_buffered, job->buffered);
    g_cond_signal(&job->changed);
    g_mutex_unlock(&job->lock);
    return SG_CHUNK_ACCEPT;
}

static void
on_network_done(SgTransferId id, const SgTransferResult *result, gpointer data)
{
    SgDownloadJob *job = data;
    g_assert_cmpuint(id, ==, job->transfer_id);
    job->transfer_id = 0;

    g_mutex_lock(&job->lock);
    job->network_done = TRUE;
    job->expected_received = result->received_bytes;
    if (result->response.content_length >= 0) {
        job->total = result->response.content_length;
    }

    if (result->status != SG_TRANSFER_SUCCESS) {
        if (job->failure == NULL) {
            /* Avoid reflecting URLs or credentials from transport diagnostics. */
            gchar *message = g_strdup_printf(
                "HTTP transfer failed (status=%d, HTTP=%ld, transport=%d)",
                result->status, result->http_status, result->transport_code);
            fail_locked(job, message);
            g_free(message);
        } else {
            job->stop = TRUE;
        }
    } else if (result->response.http_status != 200 ||
               !result->response.identity_encoding ||
               result->response.has_content_range ||
               (job->total >= 0 && (guint64) job->total != result->received_bytes)) {
        fail_locked(job, "Final response was incomplete or incompatible");
    }
    g_cond_signal(&job->changed);
    g_mutex_unlock(&job->lock);
    notify_owner(job);
}

static void
emit_progress(SgDownloadJob *job)
{
    if (job->on_progress == NULL || job->closing) {
        return;
    }
    SgJobProgress progress;
    g_mutex_lock(&job->lock);
    progress.written_bytes = job->written;
    progress.total_bytes = job->total;
    progress.buffered_bytes = job->buffered;
    progress.backpressure_pauses = job->pause_count;
    g_mutex_unlock(&job->lock);

    gint64 now = g_get_monotonic_time();
    gint64 elapsed = now - job->last_tick;
    guint64 delta = progress.written_bytes - job->last_written;
    progress.speed_bytes_sec = 0;
    if (elapsed > 0) {
        gdouble rate = (gdouble) delta * (gdouble) G_USEC_PER_SEC / (gdouble) elapsed;
        progress.speed_bytes_sec = rate >= (gdouble) G_MAXUINT64
            ? G_MAXUINT64 : (guint64) rate;
    }
    job->last_written = progress.written_bytes;
    job->last_tick = now;
    job->notifying = TRUE;
    job->on_progress(&progress, job->user_data);
    job->notifying = FALSE;
}

static gboolean
progress_tick(gpointer data)
{
    SgDownloadJob *job = data;
    emit_progress(job);
    return G_SOURCE_CONTINUE;
}

static gboolean
owner_event(gpointer data)
{
    SgDownloadJob *job = data;
    g_return_val_if_fail(job->owner == g_thread_self(), G_SOURCE_REMOVE);
    g_atomic_int_set(&job->pending_event, 0);
    if (job->closing || job->delivered) {
        return G_SOURCE_REMOVE;
    }

    g_mutex_lock(&job->lock);
    gboolean start = job->ready && !job->network_started && !job->stop &&
        !job->writer_done;
    gboolean stop = job->stop;
    gboolean resume = !stop && job->paused_needed > 0 &&
        job->paused_needed <= SG_BUFFER_LIMIT - job->buffered &&
        job->chunks < SG_CHUNK_LIMIT;
    if (resume) {
        job->paused_needed = 0;
    }
    g_mutex_unlock(&job->lock);

    if (start) {
        job->network_started = TRUE;
        SgNetworkRequest request = {
            .url = job->url,
            .timeout_ms = job->timeout_ms,
            .on_done = on_network_done,
            .user_data = job,
            .on_headers = on_headers,
            .on_chunk = on_chunk
        };
        GError *error = NULL;
        job->transfer_id = sg_network_get(job->network, &request, &error);
        if (job->transfer_id == 0) {
            fail_job(job, error != NULL ? error->message : "Cannot start request");
            g_clear_error(&error);
        }
    }

    if (job->transfer_id != 0 && stop) {
        GError *error = NULL;
        if (!sg_network_cancel(job->network, job->transfer_id, &error)) {
            g_warning("Network cancellation failed: %s",
                      error != NULL ? error->message : "Unknown error");
            g_clear_error(&error);
        }
    } else if (job->transfer_id != 0 && resume) {
        GError *error = NULL;
        if (!sg_network_unpause(job->network, job->transfer_id, &error)) {
            fail_job(job, error != NULL ? error->message : "Cannot resume receiving");
            g_clear_error(&error);
        }
    }

    g_mutex_lock(&job->lock);
    gboolean done = job->writer_done && job->transfer_id == 0;
    SgJobResult result = {
        .success = job->success,
        .destination = job->destination,
        .message = job->success ? "Download completed" : job->failure,
        .written_bytes = job->written,
        .total_bytes = job->total,
        .peak_buffered_bytes = job->peak_buffered,
        .backpressure_pauses = job->pause_count
    };
    g_mutex_unlock(&job->lock);

    if (done) {
        job->delivered = TRUE;
        if (job->progress_timer != NULL) {
            g_source_destroy(job->progress_timer);
        }
        emit_progress(job);
        job->notifying = TRUE;
        job->on_done(&result, job->user_data);
        job->notifying = FALSE;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

SgDownloadJob *
sg_download_job_start(SgNetwork *network, GMainContext *context,
                      const SgJobOptions *options, GError **error)
{
    if (network == NULL || options == NULL || options->url == NULL ||
        *options->url == '\0' || options->destination == NULL ||
        *options->destination == '\0' || options->on_done == NULL ||
        options->timeout_ms < 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Network, URL, output filename and completion required");
        return NULL;
    }

    SgDownloadJob *job = g_new0(SgDownloadJob, 1);
    job->network = network;
    job->context = context != NULL
        ? g_main_context_ref(context) : g_main_context_ref_thread_default();
    job->owner = g_thread_ref(g_thread_self());
    job->url = g_strdup(options->url);
    job->destination = g_canonicalize_filename(options->destination, NULL);
    job->timeout_ms = options->timeout_ms;
    job->on_progress = options->on_progress;
    job->on_done = options->on_done;
    job->user_data = options->user_data;
    job->total = -1;
    job->last_tick = g_get_monotonic_time();
    g_mutex_init(&job->lock);
    g_cond_init(&job->changed);
    g_queue_init(&job->queue);

    job->events = g_source_new(&source_functions, sizeof(JobSource));
    ((JobSource *) job->events)->job = job;
    g_source_set_callback(job->events, owner_event, job, NULL);
    if (g_source_attach(job->events, job->context) == 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Cannot attach writer notification source");
        sg_download_job_free(job);
        return NULL;
    }

    job->progress_timer = g_timeout_source_new(200);
    g_source_set_callback(job->progress_timer, progress_tick, job, NULL);
    if (g_source_attach(job->progress_timer, job->context) == 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Cannot attach progress timer");
        sg_download_job_free(job);
        return NULL;
    }

    job->writer = g_thread_try_new("swiftget-writer", writer_main, job, error);
    if (job->writer == NULL) {
        sg_download_job_free(job);
        return NULL;
    }
    return job;
}

void
sg_download_job_free(SgDownloadJob *job)
{
    if (job == NULL) {
        return;
    }
    g_return_if_fail(job->owner == g_thread_self());
    g_return_if_fail(!job->notifying);

    job->closing = TRUE;
    g_mutex_lock(&job->lock);
    job->stop = TRUE;
    g_cond_signal(&job->changed);
    g_mutex_unlock(&job->lock);

    if (job->transfer_id != 0) {
        GError *error = NULL;
        if (!sg_network_cancel(job->network, job->transfer_id, &error)) {
            g_warning("Cannot detach live download: %s",
                      error != NULL ? error->message : "Unknown error");
            g_clear_error(&error);
            /* Do not free while a callback still references the job.
             * Under the owner-thread, nonreentrant contract this should
             * not occur. A failed engine may already have called on_done. */
            if (job->transfer_id != 0) {
                return;
            }
        }
    }
    if (job->writer != NULL) {
        g_thread_join(job->writer);
    }
    if (job->events != NULL) {
        g_source_destroy(job->events);
        g_source_unref(job->events);
    }
    if (job->progress_timer != NULL) {
        g_source_destroy(job->progress_timer);
        g_source_unref(job->progress_timer);
    }

    g_free(job->failure);
    g_free(job->destination);
    g_free(job->url);
    g_cond_clear(&job->changed);
    g_mutex_clear(&job->lock);
    g_main_context_unref(job->context);
    g_thread_unref(job->owner);
    g_free(job);
}
