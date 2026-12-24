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
#include <sys/stat.h>
#endif

#define SG_BUFFER_LIMIT ((gsize) 2 * 1024 * 1024)
#define SG_CHUNK_LIMIT 128U

struct SgJobResume {
    gchar *path;
    gchar *etag;
    gchar *effective_url;
    guint64 bytes;
    gint64 total;
#ifndef G_OS_WIN32
    dev_t device;
    ino_t inode;
    gboolean allow_tail;
#endif
};

static gboolean
resume_path_matches(const SgJobResume *resume, const gchar *path)
{
#ifdef G_OS_WIN32
    (void) resume; (void) path;
    return FALSE;
#else
    struct stat info;
    return resume != NULL && path != NULL && lstat(path, &info) == 0 &&
        S_ISREG(info.st_mode) && info.st_dev == resume->device && info.st_ino == resume->inode;
#endif
}

void
sg_job_resume_release(SgJobResume *resume)
{
    if (resume == NULL) return;
    g_free(resume->path);
    g_free(resume->etag);
    g_free(resume->effective_url);
    g_free(resume);
}

void
sg_job_resume_free(SgJobResume *resume)
{
    if (resume != NULL && resume_path_matches(resume, resume->path) &&
        g_unlink(resume->path) != 0 && errno != ENOENT) {
        g_warning("Could not remove paused transfer partial: %s", g_strerror(errno));
    }
    sg_job_resume_release(resume);
}

SgJobResume *
sg_job_resume_from_record(const SgRecoveryRecord *r)
{
#ifdef G_OS_WIN32
    (void) r;
    return NULL;
#else
    if (!sg_recovery_valid_prefix(r)) return NULL;
    struct stat info;
    if (lstat(r->partial_path, &info) != 0 || !S_ISREG(info.st_mode)) return NULL;
    SgJobResume *resume = g_new0(SgJobResume, 1);
    resume->path = g_strdup(r->partial_path);
    resume->etag = g_strdup(r->etag);
    resume->effective_url = g_strdup(r->effective_url);
    resume->bytes = r->bytes;
    resume->total = r->total;
    resume->device = (dev_t) g_ascii_strtoull(r->device, NULL, 10);
    resume->inode = (ino_t) g_ascii_strtoull(r->inode, NULL, 10);
    resume->allow_tail = TRUE;
    if (resume->device != info.st_dev || resume->inode != info.st_ino) {
        sg_job_resume_release(resume);
        return NULL;
    }
    return resume;
#endif
}

guint64 sg_job_resume_bytes(const SgJobResume *resume)
{
    return resume == NULL ? 0 : resume->bytes;
}

gint64 sg_job_resume_total(const SgJobResume *resume)
{
    return resume == NULL ? -1 : resume->total;
}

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
    SgRecovery *recovery;
    gint64 recovery_id;
    gboolean network_started;
    SgJobResume *input_resume;
    SgJobResume *output_resume;
    guint64 offset; /* immutable after start */
    gchar *etag;
    gchar *effective_url;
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
    gboolean pause_requested;
    gboolean cancel_requested;
    gboolean finalizing;
    gboolean retryable;
    gboolean restart_required;
    gboolean recovery_failed;
    gboolean preserve_requested;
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

static void
recovery_error(SgDownloadJob *job, GError *error)
{
    g_mutex_lock(&job->lock);
    job->recovery_failed = TRUE;
    fail_locked(job, error != NULL ? error->message : "Recovery checkpoint failed");
    g_mutex_unlock(&job->lock);
    g_clear_error(&error);
    notify_owner(job);
}

/* Only the writer calls this, after a complete sequence of writes. The
 * database records the confirmed durable offset, not the UI byte counter. */
static gboolean
checkpoint_file(SgDownloadJob *job, gint fd, const gchar *path,
                SgRecoveryPhase phase, gboolean sync_directory)
{
    if (job->recovery == NULL) return TRUE;
#ifdef G_OS_WIN32
    (void) fd; (void) path; (void) phase; (void) sync_directory;
    recovery_error(job, NULL);
    return FALSE;
#else
    struct stat info;
    if (!sync_file(fd, job)) return FALSE;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0) {
        recovery_error(job, NULL);
        return FALSE;
    }
    GError *error = NULL;
    if (sync_directory && !sg_recovery_sync_parent(path, &error)) {
        recovery_error(job, error);
        return FALSE;
    }

    g_mutex_lock(&job->lock);
    guint64 written = job->written;
    gint64 total = job->total;
    gchar *etag = g_strdup(job->etag);
    gchar *effective = g_strdup(job->effective_url);
    g_mutex_unlock(&job->lock);

    gboolean valid = written == (guint64) info.st_size && written <= G_MAXINT64;
    guint64 durable = written;
    if (phase == SG_RECOVERY_PUBLISH_READY) {
        /* Unknown-length completed transfers are proven by their actual size. */
        total = (gint64) written;
    } else if (!sg_network_strong_etag(etag) || effective == NULL || total <= 0 ||
               written >= (guint64) total) {
        durable = 0;
        total = -1;
        g_clear_pointer(&etag, g_free);
        g_clear_pointer(&effective, g_free);
    }
    gchar *device = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info.st_dev);
    gchar *inode = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info.st_ino);
    gboolean ok = valid && sg_recovery_checkpoint(job->recovery, job->recovery_id,
        path, etag, effective, device, inode, durable, total, phase, &error);
    g_free(device); g_free(inode); g_free(etag); g_free(effective);
    if (!ok) recovery_error(job, error);
    return ok;
#endif
}

static gboolean
checkpoint_eligible(SgDownloadJob *job)
{
    g_mutex_lock(&job->lock);
    gboolean eligible = job->recovery != NULL && job->written > 0 &&
        job->total > 0 && job->written < (guint64) job->total &&
        job->etag != NULL && job->effective_url != NULL;
    g_mutex_unlock(&job->lock);
    return eligible;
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
    gint64 last_checkpoint = 0;
    gboolean proof_saved = FALSE;
    gboolean paused_prefix_saved = FALSE;
    gboolean journal_created = FALSE;
#ifndef G_OS_WIN32
    struct stat owned_info;
    gboolean have_identity = FALSE;
#endif

    gchar *directory = g_path_get_dirname(job->destination);
    gchar *partial = job->input_resume != NULL
        ? g_steal_pointer(&job->input_resume->path)
        : g_build_filename(directory, ".swiftget-part-XXXXXX", NULL);
    g_free(directory);

    owns_partial = job->input_resume != NULL &&
        resume_path_matches(job->input_resume, partial);
#ifndef G_OS_WIN32
    if (owns_partial && lstat(partial, &owned_info) == 0) have_identity = TRUE;
#endif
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
    if (job->input_resume != NULL) {
#ifdef G_OS_WIN32
        g_mutex_lock(&job->lock);
        job->restart_required = TRUE;
        fail_locked(job, "Range resume not supported on this platform");
        g_mutex_unlock(&job->lock);
        goto finished;
#else
        struct stat info;
        fd = g_open(partial, flags | O_APPEND | O_NOFOLLOW, 0600);
        if (fd < 0 || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
            info.st_size < 0 ||
            (job->input_resume->allow_tail
                ? ((guint64) info.st_size < job->offset ||
                   (guint64) info.st_size > (guint64) job->input_resume->total)
                : (guint64) info.st_size != job->offset) ||
            info.st_dev != job->input_resume->device ||
            info.st_ino != job->input_resume->inode) {
            g_mutex_lock(&job->lock);
            job->restart_required = TRUE;
            fail_locked(job, "Paused file is missing or does not match retained prefix");
            g_mutex_unlock(&job->lock);
            goto finished;
        }
        owns_partial = TRUE;
        owned_info = info;
        have_identity = TRUE;
        /* Discard writes that reached the filesystem after the last durable
         * SQLite checkpoint. Resume strictly at the journaled offset. */
        if ((guint64) info.st_size != job->offset &&
            ftruncate(fd, (off_t) job->offset) != 0) {
            fail_errno(job, "Cannot truncate uncheckpointed tail");
            goto finished;
        }
#endif
    } else {
        fd = g_mkstemp_full(partial, flags, 0600);
        if (fd == -1) {
            fail_errno(job, "Cannot create partial file");
            goto finished;
        }
        owns_partial = TRUE;
#ifndef G_OS_WIN32
        if (fstat(fd, &owned_info) != 0 || !S_ISREG(owned_info.st_mode)) {
            fail_errno(job, "Cannot identify temporary file");
            goto finished;
        }
        have_identity = TRUE;
#endif
    }

    /* Record the owned filename before starting HTTP. A zero-byte record
     * is useful for cleanup but is never accepted for range resume. */
    if (job->recovery != NULL) {
        if (!checkpoint_file(job, fd, partial, SG_RECOVERY_PREFIX, TRUE))
            goto finished;
        journal_created = TRUE;
    }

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
            gboolean pause = job->pause_requested;
            job->finalizing = TRUE;
            if (!correct) {
                fail_locked(job, "Written byte count differs from received byte count");
            }
            gboolean keep = pause && correct && job->etag != NULL &&
                job->effective_url != NULL && job->written > 0 &&
                job->total > 0 && job->written < (guint64) job->total;
#ifdef G_OS_WIN32
            keep = FALSE;
#endif
            g_mutex_unlock(&job->lock);
            if (!correct || (pause && !keep)) break;
            if (job->recovery != NULL) {
                SgRecoveryPhase phase = pause ? SG_RECOVERY_PREFIX : SG_RECOVERY_PUBLISH_READY;
                if (!checkpoint_file(job, fd, partial, phase, TRUE)) break;
                proof_saved = phase == SG_RECOVERY_PUBLISH_READY;
                paused_prefix_saved = phase == SG_RECOVERY_PREFIX && keep;
            } else if (!sync_file(fd, job)) break;

#ifndef G_OS_WIN32
            struct stat info;
            if (keep && (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
                info.st_size < 0 || (guint64) info.st_size != job->written)) {
                fail_job(job, "Cannot verify retained partial file");
                break;
            }
#endif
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
            if (keep && !stopped) {
#ifndef G_OS_WIN32
                SgJobResume *token = g_new0(SgJobResume, 1);
                token->path = g_strdup(partial);
                token->etag = g_strdup(job->etag);
                token->effective_url = g_strdup(job->effective_url);
                token->bytes = job->written;
                token->total = job->total;
                token->device = info.st_dev;
                token->inode = info.st_ino;
                job->output_resume = token;
                owns_partial = FALSE;
#endif
            }
            g_mutex_unlock(&job->lock);
            if (!pause && !stopped) {
                published = publish_file(job, partial);
                if (published && job->recovery != NULL) {
                    GError *error = NULL;
                    if (!sg_recovery_sync_parent(job->destination, &error)) {
                        /* The final name may exist, but keep its durable proof
                         * and stop the manager rather than claim clean persistence. */
                        recovery_error(job, error);
                        owns_partial = FALSE;
                    }
                }
#ifdef G_OS_WIN32
                if (published) {
                    owns_partial = FALSE;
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
        if (!wrote) break;
        gint64 now = g_get_monotonic_time();
        if (now - last_checkpoint >= G_USEC_PER_SEC && checkpoint_eligible(job)) {
            if (!checkpoint_file(job, fd, partial, SG_RECOVERY_PREFIX, FALSE)) break;
            last_checkpoint = now;
        }
    }

finished:
    /* Clean shutdown can retain the latest synchronized prefix. A hard crash
     * relies on the last already-committed checkpoint instead. */
    g_mutex_lock(&job->lock);
    gboolean preserve = job->recovery != NULL && job->preserve_requested &&
        !job->cancel_requested && !job->failure && !published;
    g_mutex_unlock(&job->lock);
    if (preserve && (proof_saved || paused_prefix_saved)) {
        owns_partial = FALSE;
    } else if (preserve && fd >= 0 && checkpoint_eligible(job) &&
               checkpoint_file(job, fd, partial, SG_RECOVERY_PREFIX, TRUE)) {
        owns_partial = FALSE;
        journal_created = TRUE;
    }
    if (fd != -1) {
        (void) g_close(fd, NULL);
    }
    gboolean removed = FALSE;
    if (owns_partial) {
#ifndef G_OS_WIN32
        struct stat current;
        gboolean safe = have_identity && lstat(partial, &current) == 0 &&
            S_ISREG(current.st_mode) && current.st_dev == owned_info.st_dev &&
            current.st_ino == owned_info.st_ino;
#else
        gboolean safe = TRUE;
#endif
        if (safe) {
            removed = g_unlink(partial) == 0 || errno == ENOENT;
            if (!removed) g_warning("Could not remove temporary download: %s", g_strerror(errno));
        } else if (!g_file_test(partial, G_FILE_TEST_EXISTS) &&
                   !g_file_test(partial, G_FILE_TEST_IS_SYMLINK)) {
            removed = TRUE;
        }
    }
    if (removed && job->recovery != NULL) {
        (void) sg_recovery_sync_parent(partial, NULL);
        if (!published && journal_created) {
            GError *error = NULL;
            if (!sg_recovery_clear_checkpoint(job->recovery, job->recovery_id, &error))
                recovery_error(job, error);
        }
    }
    g_free(partial);

    g_mutex_lock(&job->lock);
    while (!g_queue_is_empty(&job->queue)) {
        g_bytes_unref(g_queue_pop_head(&job->queue));
    }
    job->buffered = 0;
    job->chunks = 0;
    if (!published && job->failure == NULL && !job->pause_requested && !job->cancel_requested) {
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
    gboolean allowed;
    if (job->offset == 0) {
        allowed = response->http_status == 200 &&
            response->identity_encoding && !response->has_content_range;
        if (allowed) {
            job->total = response->content_length;
            g_free(job->etag);
            g_free(job->effective_url);
            job->etag = g_strdup(response->etag);
            job->effective_url = g_strdup(response->effective_url);
        }
    } else {
        gchar *expected = g_strdup_printf("bytes %" G_GUINT64_FORMAT
            "-%" G_GINT64_FORMAT "/%" G_GINT64_FORMAT, job->offset,
            job->total - 1, job->total);
        allowed = response->http_status == 206 && response->identity_encoding &&
            g_strcmp0(response->content_range, expected) == 0 &&
            response->content_length == job->total - (gint64) job->offset &&
            g_strcmp0(response->etag, job->etag) == 0 &&
            g_strcmp0(response->effective_url, job->effective_url) == 0;
        g_free(expected);
        if (!allowed) job->restart_required = TRUE;
    }
    if (!allowed) {
        fail_locked(job, job->offset == 0
            ? "Expected a complete HTTP 200 identity-encoded response"
            : "Server did not return the validated remaining range");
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

    if (job->pause_requested) {
        g_mutex_unlock(&job->lock);
        return SG_CHUNK_ABORT;
    }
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
    job->expected_received = job->offset + result->received_bytes;
    if (job->stop || job->cancel_requested || job->pause_requested) {
        /* A requested pause drains the accepted prefix. Cancellation drops it. */
    } else if (result->status != SG_TRANSFER_SUCCESS) {
        if (job->failure == NULL) {
            job->retryable = result->retryable;
            if (job->offset > 0 && (result->http_status == 412 ||
                result->http_status == 416 || (result->http_status >= 300 &&
                result->http_status < 400))) job->restart_required = TRUE;
            gchar *message = g_strdup_printf(
                "HTTP transfer failed (status=%d, HTTP=%ld, transport=%d)",
                result->status, result->http_status, result->transport_code);
            fail_locked(job, message);
            g_free(message);
        }
    } else if ((job->offset == 0 && (result->response.http_status != 200 ||
               result->response.has_content_range)) ||
               (job->offset > 0 && result->response.http_status != 206) ||
               !result->response.identity_encoding ||
               (job->total >= 0 && (guint64) job->total != job->expected_received)) {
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
    gboolean interrupt = job->pause_requested || job->stop;
    if (job->pause_requested && !job->network_started) {
        job->network_done = TRUE;
        job->expected_received = job->offset;
        g_cond_signal(&job->changed);
    }
    gboolean start = job->ready && !job->network_started && !interrupt &&
        !job->writer_done;
    gboolean stop = interrupt;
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
            .on_chunk = on_chunk,
            .range_start = (gint64) job->offset,
            .if_range = job->etag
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
        .message = job->success ? "Download completed" :
            job->failure != NULL ? job->failure :
            job->cancel_requested ? "Download cancelled" : "Download paused",
        .written_bytes = job->written,
        .total_bytes = job->total,
        .peak_buffered_bytes = job->peak_buffered,
        .backpressure_pauses = job->pause_count,
        .outcome = job->success ? SG_JOB_COMPLETED :
            job->cancel_requested ? SG_JOB_CANCELLED :
            job->failure != NULL ? SG_JOB_FAILED :
            job->pause_requested ? SG_JOB_PAUSED : SG_JOB_FAILED,
        .retryable = job->retryable,
        .restart_required = job->restart_required,
        .recovery_failed = job->recovery_failed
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
        options->timeout_ms < 0 ||
        (options->recovery != NULL && options->recovery_id <= 0)) {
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
    job->recovery = options->recovery;
    job->recovery_id = options->recovery_id;
    job->total = -1;
    if (options->resume != NULL && *options->resume != NULL) {
        SgJobResume *token = *options->resume;
        job->offset = token->bytes;
        job->written = token->bytes;
        job->last_written = token->bytes;
        job->total = token->total;
        job->etag = g_strdup(token->etag);
        job->effective_url = g_strdup(token->effective_url);
    }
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

    if (options->resume != NULL) job->input_resume = *options->resume;
    job->writer = g_thread_try_new("swiftget-writer", writer_main, job, error);
    if (job->writer == NULL) {
        job->input_resume = NULL;
        sg_download_job_free(job);
        return NULL;
    }
    if (options->resume != NULL) *options->resume = NULL;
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
    job->preserve_requested = job->recovery != NULL && !job->cancel_requested;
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

    if (job->recovery != NULL && job->preserve_requested) {
        sg_job_resume_release(job->input_resume);
        sg_job_resume_release(job->output_resume);
    } else {
        sg_job_resume_free(job->input_resume);
        sg_job_resume_free(job->output_resume);
    }
    g_free(job->etag);
    g_free(job->effective_url);
    g_free(job->failure);
    g_free(job->destination);
    g_free(job->url);
    g_cond_clear(&job->changed);
    g_mutex_clear(&job->lock);
    g_main_context_unref(job->context);
    g_thread_unref(job->owner);
    g_free(job);
}

static gboolean
request_interrupt(SgDownloadJob *job, gboolean pause)
{
    g_return_val_if_fail(job != NULL && job->owner == g_thread_self() &&
        !job->notifying && !job->closing && !job->delivered, FALSE);
    g_mutex_lock(&job->lock);
    gboolean allowed = !job->finalizing && !job->writer_done &&
        !job->stop && !job->cancel_requested &&
        (!pause || (!job->network_done && !job->pause_requested));
    if (allowed) {
        job->pause_requested = pause;
        job->cancel_requested = !pause;
        if (!pause) job->stop = TRUE;
        g_cond_signal(&job->changed);
    }
    g_mutex_unlock(&job->lock);
    if (allowed) notify_owner(job);
    return allowed;
}

gboolean sg_download_job_pause(SgDownloadJob *job)
{
    return request_interrupt(job, TRUE);
}

gboolean sg_download_job_cancel(SgDownloadJob *job)
{
    return request_interrupt(job, FALSE);
}

SgJobResume *sg_download_job_take_resume(SgDownloadJob *job)
{
    g_return_val_if_fail(job != NULL && job->owner == g_thread_self() &&
        job->delivered && !job->notifying, NULL);
    return g_steal_pointer(&job->output_resume);
}
