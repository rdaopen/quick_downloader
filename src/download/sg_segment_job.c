#define G_LOG_DOMAIN "SwiftGet-Segments"
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "swiftget/sg_segment_job.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>

#ifndef G_OS_WIN32
#include <unistd.h>
#include <sys/stat.h>

#define BUFFER_LIMIT ((gsize) 2 * 1024 * 1024)
#define CHUNK_LIMIT 128U

typedef enum {
    SEG_READY, SEG_ACTIVE, SEG_DRAIN_OK, SEG_DRAIN_RETRY, SEG_SYNCING, SEG_COMPLETE
} SegmentState;

typedef struct {
    SgSegmentJob *job;
    SgSegmentRange range;
    guint index;
    SgTransferId id; /* owner-thread only */
    SegmentState state; /* lock */
    guint64 accepted;
    guint64 written;
    guint pending;
    gsize paused_needed;
    gboolean headers_valid;
    guint retries;
    gint64 due;
} Segment;

typedef struct {
    Segment *segment;
    gint64 offset;
    GBytes *bytes;
    gsize size;
} Chunk;

struct SgSegmentResume {
    gchar *path;
    gchar *etag;
    gchar *effective_url;
    gint64 total;
    guint count;
    guint mask;
    guint64 device;
    guint64 inode;
};

struct SgSegmentJob {
    SgNetwork *network;
    GMainContext *context;
    GThread *owner;
    GThread *writer;
    GSource *events;
    GSource *timer;
    gchar *url;
    gchar *destination;
    gchar *etag;
    gchar *effective_url;
    SgSegmentJobOptions options;
    SgSegmentResume *input;
    SgSegmentResume *output;
    SgTransferId probe_id;
    gboolean probe_started;
    gboolean probe_done;
    gboolean probe_headers;
    gboolean writer_started;
    gboolean closing;
    gboolean notifying;
    gboolean delivered;
    gint64 last_tick;
    guint64 last_progress;
    gint pending_event;

    /* Immutable geometry after writer starts; mutable state under lock. */
    GMutex lock;
    GCond changed;
    GQueue queue;
    Segment segments[SG_SEGMENTS_MAX];
    gint64 total;
    guint count;
    guint mask;
    guint retries;
    gsize buffered;
    gsize peak;
    guint chunks;
    guint64 pause_count;
    gboolean ready;
    gboolean stop;
    gboolean pause_requested;
    gboolean cancel_requested;
    gboolean shutdown_requested;
    gboolean finalizing;
    gboolean worker_done;
    gboolean success;
    gboolean fallback;
    gboolean recovery_failed;
    gchar *failure;
};

typedef struct {
    GSource base;
    SgSegmentJob *job;
} SegmentSource;

static void
wake_owner(SgSegmentJob *job)
{
    g_atomic_int_set(&job->pending_event, 1);
    g_main_context_wakeup(job->context);
}

static gboolean
source_prepare(GSource *source, gint *timeout)
{
    *timeout = -1;
    return g_atomic_int_get(&((SegmentSource *) source)->job->pending_event) != 0;
}

static gboolean
source_check(GSource *source)
{
    return g_atomic_int_get(&((SegmentSource *) source)->job->pending_event) != 0;
}

static gboolean
source_dispatch(GSource *source, GSourceFunc callback, gpointer data)
{
    (void) source;
    return callback != NULL ? callback(data) : G_SOURCE_REMOVE;
}

static GSourceFuncs source_funcs = {
    .prepare = source_prepare, .check = source_check, .dispatch = source_dispatch
};

static gboolean
identity_matches(const gchar *path, guint64 device, guint64 inode)
{
    struct stat info;
    return path != NULL && lstat(path, &info) == 0 && S_ISREG(info.st_mode) &&
        (guint64) info.st_dev == device && (guint64) info.st_ino == inode;
}

void
sg_segment_resume_release(SgSegmentResume *r)
{
    if (r == NULL) return;
    g_free(r->path);
    g_free(r->etag);
    g_free(r->effective_url);
    g_free(r);
}

void
sg_segment_resume_free(SgSegmentResume *r)
{
    if (r != NULL && identity_matches(r->path, r->device, r->inode) &&
        g_unlink(r->path) != 0 && errno != ENOENT)
        g_warning("Could not remove segment partial: %s", g_strerror(errno));
    sg_segment_resume_release(r);
}

static SgSegmentResume *
new_token(const gchar *path, const gchar *etag, const gchar *effective_url,
          gint64 total, guint count, guint mask, guint64 device, guint64 inode)
{
    SgSegmentResume *r = g_new0(SgSegmentResume, 1);
    r->path = g_strdup(path);
    r->etag = g_strdup(etag);
    r->effective_url = g_strdup(effective_url);
    r->total = total;
    r->count = count;
    r->mask = mask;
    r->device = device;
    r->inode = inode;
    return r;
}

SgSegmentResume *
sg_segment_resume_from_record(const SgRecoveryRecord *r)
{
    if (!sg_recovery_valid_segments(r)) return NULL;
    return new_token(r->partial_path, r->etag, r->effective_url,
                     r->total, r->segment_count, r->segment_mask,
                     g_ascii_strtoull(r->device, NULL, 10),
                     g_ascii_strtoull(r->inode, NULL, 10));
}

guint64
sg_segment_resume_bytes(const SgSegmentResume *r)
{
    return r != NULL ? sg_segment_mask_bytes(r->total, r->count, r->mask) : 0;
}

gint64 sg_segment_resume_total(const SgSegmentResume *r) { return r != NULL ? r->total : -1; }

void
sg_segment_resume_counts(const SgSegmentResume *r, guint *total, guint *completed)
{
    if (total != NULL) *total = r != NULL ? r->count : 0;
    if (completed != NULL) *completed = r != NULL ? sg_segment_mask_count(r->mask) : 0;
}

/* Caller holds lock. Preserve first reason and never turn a user-requested
 * pause into a network failure just because cancellation completes. */
static void
fail_locked(SgSegmentJob *j, gboolean fallback, const gchar *message)
{
    if (j->failure == NULL) {
        j->failure = g_strdup(message != NULL ? message : "Segmented download failed");
        j->fallback = fallback;
    }
    j->stop = TRUE;
    g_cond_signal(&j->changed);
}

static void
fail_job(SgSegmentJob *j, gboolean fallback, gboolean recovery, const gchar *message)
{
    g_mutex_lock(&j->lock);
    if (recovery) j->recovery_failed = TRUE;
    fail_locked(j, fallback, message);
    g_mutex_unlock(&j->lock);
    wake_owner(j);
}

static void
fail_errno(SgSegmentJob *j, const gchar *operation)
{
    gint code = errno;
    gchar *message = g_strdup_printf("%s: %s", operation, g_strerror(code));
    fail_job(j, FALSE, FALSE, message);
    g_free(message);
}

static void
recovery_error(SgSegmentJob *j, GError *error)
{
    fail_job(j, FALSE, TRUE, error != NULL ? error->message : "Segment checkpoint failed");
    g_clear_error(&error);
}

static gboolean
probe_headers(SgTransferId id, const SgNetworkResponse *r, gpointer data)
{
    (void) id;
    SgSegmentJob *j = data;
    SgSegmentRange range;
    gint64 total = 0;
    gboolean valid = sg_segment_parse_range(r->content_range, &range, &total) &&
        range.start == 0 && range.end == 0 &&
        sg_segment_matches(r, (SgSegmentRange){0, 0}, total, r->etag, r->effective_url);
    guint count = 0;
    if (valid) {
        if (j->input != NULL) {
            count = j->input->count;
            valid = total == j->input->total && g_strcmp0(r->etag, j->input->etag) == 0 &&
                g_strcmp0(r->effective_url, j->input->effective_url) == 0;
        } else {
            count = sg_segment_choose_count(total, j->options.max_parallel, j->options.min_file_size);
            valid = count >= 2;
        }
    }
    if (valid) {
        j->etag = g_strdup(r->etag);
        j->effective_url = g_strdup(r->effective_url);
        j->total = total;
        j->count = count;
        j->probe_headers = TRUE;
    }
    return valid;
}

static gboolean
probe_data(SgTransferId id, const guint8 *data, gsize length, gpointer user_data)
{
    (void) id; (void) data; (void) user_data;
    return length <= 1;
}

static void
probe_done(SgTransferId id, const SgTransferResult *r, gpointer data)
{
    SgSegmentJob *j = data;
    g_assert_cmpuint(id, ==, j->probe_id);
    j->probe_id = 0;
    j->probe_done = TRUE;
    g_mutex_lock(&j->lock);
    if (!j->stop && (!j->probe_headers || r->status != SG_TRANSFER_SUCCESS ||
                     r->received_bytes != 1)) {
        fail_locked(j, TRUE, "Server or file not eligible for validated ranges");
    }
    g_mutex_unlock(&j->lock);
    wake_owner(j);
}

static gboolean
segment_headers(SgTransferId id, const SgNetworkResponse *r, gpointer data)
{
    (void) id;
    Segment *s = data;
    SgSegmentJob *j = s->job;
    g_mutex_lock(&j->lock);
    gboolean valid = !j->stop &&
        sg_segment_matches(r, s->range, j->total, j->etag, j->effective_url);
    if (valid) {
        s->headers_valid = TRUE;
    } else if (!j->stop) {
        fail_locked(j, TRUE, "Incompatible range response; discard segmented partial");
    }
    g_mutex_unlock(&j->lock);
    if (!valid) wake_owner(j);
    return valid;
}

static SgChunkAction
segment_chunk(SgTransferId id, const guint8 *data, gsize length, gpointer user_data)
{
    (void) id;
    Segment *s = user_data;
    SgSegmentJob *j = s->job;
    g_mutex_lock(&j->lock);
    guint64 total = (guint64) (s->range.end - s->range.start + 1);
    if (j->stop) {
        g_mutex_unlock(&j->lock);
        return SG_CHUNK_ABORT;
    }
    if (!s->headers_valid || s->state != SEG_ACTIVE || s->accepted > total ||
        (guint64) length > total - s->accepted || length > BUFFER_LIMIT) {
        fail_locked(j, TRUE, "Range body exceeds validated segment boundary");
        g_mutex_unlock(&j->lock);
        wake_owner(j);
        return SG_CHUNK_ABORT;
    }
    if (length > BUFFER_LIMIT - j->buffered || j->chunks >= CHUNK_LIMIT) {
        s->paused_needed = length;
        j->pause_count++;
        g_mutex_unlock(&j->lock);
        return SG_CHUNK_PAUSE; /* libcurl replays the unconsumed chunk */
    }
    Chunk *c = g_new0(Chunk, 1);
    c->segment = s;
    c->offset = s->range.start + (gint64) s->accepted;
    c->bytes = g_bytes_new(data, length);
    c->size = length;
    s->accepted += (guint64) length;
    s->pending++;
    j->buffered += length;
    j->chunks++;
    j->peak = MAX(j->peak, j->buffered);
    g_queue_push_tail(&j->queue, c);
    g_cond_signal(&j->changed);
    g_mutex_unlock(&j->lock);
    return SG_CHUNK_ACCEPT;
}

static void
segment_done(SgTransferId id, const SgTransferResult *r, gpointer data)
{
    Segment *s = data;
    SgSegmentJob *j = s->job;
    g_assert_cmpuint(id, ==, s->id);
    s->id = 0;
    g_mutex_lock(&j->lock);
    s->paused_needed = 0;
    if (!j->stop) {
        guint64 expected = (guint64) (s->range.end - s->range.start + 1);
        if (r->status == SG_TRANSFER_SUCCESS && s->headers_valid &&
            s->accepted == expected && r->received_bytes == expected) {
            s->state = SEG_DRAIN_OK;
        } else if (r->retryable && s->retries < j->options.max_retries) {
            s->state = SEG_DRAIN_RETRY;
        } else if (r->status == SG_TRANSFER_SINK_ERROR || r->status == SG_TRANSFER_SUCCESS ||
                   r->http_status == 412 || r->http_status == 416 ||
                   (r->http_status >= 300 && r->http_status < 400)) {
            fail_locked(j, TRUE, "Segment response no longer matches probe");
        } else {
            fail_locked(j, FALSE, "Segment transfer failed or exhausted its retry budget");
        }
    }
    g_cond_signal(&j->changed);
    g_mutex_unlock(&j->lock);
    wake_owner(j);
}

static gboolean
sync_fd(SgSegmentJob *j, gint fd)
{
    gint rc;
    do { rc = fsync(fd); } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        fail_errno(j, "Cannot synchronize segmented partial");
        return FALSE;
    }
    return TRUE;
}

static gboolean
write_chunk(SgSegmentJob *j, gint fd, Chunk *c)
{
    gsize length;
    const guint8 *data = g_bytes_get_data(c->bytes, &length);
    gsize pos = 0;
    while (pos < length) {
        off_t offset = (off_t) (c->offset + (gint64) pos);
        ssize_t n = pwrite(fd, data + pos, length - pos, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n == 0) errno = EIO;
            fail_errno(j, "Cannot write segment");
            return FALSE;
        }
        pos += (gsize) n;
    }
    return TRUE;
}

static void
chunk_free(Chunk *c)
{
    g_bytes_unref(c->bytes);
    g_free(c);
}

static gboolean
record_file(SgSegmentJob *j, const gchar *path, const struct stat *info,
            SgRecoveryPhase phase)
{
    if (j->options.recovery == NULL) return TRUE;
    gchar *dev = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info->st_dev);
    gchar *ino = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info->st_ino);
    GError *error = NULL;
    gboolean ok = sg_recovery_checkpoint(j->options.recovery, j->options.recovery_id,
        path, j->etag, j->effective_url, dev, ino,
        phase == SG_RECOVERY_PUBLISH_READY ? (guint64) j->total : 0,
        j->total, phase, &error);
    if (ok && phase == SG_RECOVERY_PREFIX) {
        ok = sg_recovery_segment_init(j->options.recovery, j->options.recovery_id,
                                      j->count, &error);
    }
    g_free(dev); g_free(ino);
    if (!ok) recovery_error(j, error);
    return ok;
}

static gboolean
clear_record(SgSegmentJob *j)
{
    if (j->options.recovery == NULL) return TRUE;
    GError *error = NULL;
    if (!sg_recovery_clear_checkpoint(j->options.recovery, j->options.recovery_id, &error)) {
        recovery_error(j, error);
        return FALSE;
    }
    return TRUE;
}

static gboolean
sync_directory(SgSegmentJob *j, const gchar *path)
{
    if (j->options.recovery == NULL) return TRUE;
    GError *error = NULL;
    if (!sg_recovery_sync_parent(path, &error)) {
        recovery_error(j, error);
        return FALSE;
    }
    return TRUE;
}

/* The only thread that touches the file descriptor. A completed bit records
 * an entire range, never a sparse hole or the overall file's apparent size. */
static gpointer
writer_main(gpointer data)
{
    SgSegmentJob *j = data;
    gchar *dir = g_path_get_dirname(j->destination);
    gchar *path = j->input != NULL ? g_strdup(j->input->path) :
        g_build_filename(dir, ".swiftget-part-XXXXXX", NULL);
    g_free(dir);
    gint fd = -1;
    struct stat info = {0};
    gboolean owned = FALSE;
    guint64 device = 0, inode = 0;
    gboolean published = FALSE, proof = FALSE;
    gboolean keep = FALSE;

    if (j->input != NULL) {
        device = j->input->device;
        inode = j->input->inode;
        owned = identity_matches(path, device, inode);
    }
    if (g_file_test(j->destination, G_FILE_TEST_EXISTS) ||
        g_file_test(j->destination, G_FILE_TEST_IS_SYMLINK)) {
        fail_job(j, FALSE, FALSE, "Destination already exists");
        goto finished;
    }
    if ((gint64) (off_t) j->total != j->total) {
        fail_job(j, TRUE, FALSE, "File exceeds supported offset range");
        goto finished;
    }
    if (j->input != NULL) {
        fd = g_open(path, O_WRONLY | O_NOFOLLOW, 0600);
        if (fd < 0 || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
            info.st_size != j->total || (guint64) info.st_dev != device ||
            (guint64) info.st_ino != inode) {
            fail_job(j, TRUE, FALSE, "Segment partial missing or inconsistent");
            goto finished;
        }
        owned = TRUE;
    } else {
        fd = g_mkstemp_full(path, O_WRONLY, 0600);
        if (fd < 0) {
            fail_errno(j, "Cannot create segmented partial");
            goto finished;
        }
        if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
            fail_errno(j, "Cannot identify segmented partial");
            goto finished;
        }
        device = (guint64) info.st_dev;
        inode = (guint64) info.st_ino;
        owned = TRUE;
        if (ftruncate(fd, (off_t) j->total) != 0) {
            fail_errno(j, "Cannot allocate segmented file length");
            goto finished;
        }
        if (!sync_fd(j, fd) || !sync_directory(j, path) ||
            !record_file(j, path, &info, SG_RECOVERY_PREFIX)) goto finished;
    }

    g_mutex_lock(&j->lock);
    j->ready = TRUE;
    g_mutex_unlock(&j->lock);
    wake_owner(j);

    for (;;) {
        g_mutex_lock(&j->lock);
        if (j->stop) {
            g_mutex_unlock(&j->lock);
            break;
        }

        Segment *drained = NULL;
        for (guint i = 0; i < j->count; i++) {
            Segment *s = &j->segments[i];
            if ((s->state == SEG_DRAIN_OK || s->state == SEG_DRAIN_RETRY) && s->pending == 0) {
                drained = s;
                break;
            }
        }

        if (drained != NULL && drained->state == SEG_DRAIN_RETRY) {
            guint delay = MIN(30U, 1U << MIN(drained->retries, 5U));
            drained->retries++;
            j->retries++;
            drained->written = 0;
            drained->accepted = 0;
            drained->headers_valid = FALSE;
            drained->due = g_get_monotonic_time() + (gint64) delay * G_USEC_PER_SEC;
            drained->state = SEG_READY;
            g_mutex_unlock(&j->lock);
            wake_owner(j);
            continue;
        }
        if (drained != NULL) {
            guint64 expected = (guint64) (drained->range.end - drained->range.start + 1);
            if (drained->written != expected || drained->accepted != expected) {
                fail_locked(j, FALSE, "Segment writer byte count mismatch");
                g_mutex_unlock(&j->lock);
                wake_owner(j);
                break;
            }
            drained->state = SEG_SYNCING;
            g_mutex_unlock(&j->lock);
            if (!sync_fd(j, fd)) break;
            if (j->options.recovery != NULL) {
                GError *error = NULL;
                if (!sg_recovery_segment_complete(j->options.recovery, j->options.recovery_id,
                                                  drained->index, &error)) {
                    recovery_error(j, error);
                    break;
                }
            }
            g_mutex_lock(&j->lock);
            drained->state = SEG_COMPLETE;
            j->mask |= 1U << drained->index;
            g_mutex_unlock(&j->lock);
            wake_owner(j);
            continue;
        }

        if (j->mask == (1U << j->count) - 1U) {
            j->finalizing = TRUE;
            g_mutex_unlock(&j->lock);
            if (!sync_fd(j, fd)) break;
            if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
                info.st_size != j->total || (guint64) info.st_dev != device ||
                (guint64) info.st_ino != inode) {
                fail_job(j, FALSE, FALSE, "Completed segment file identity mismatch");
                break;
            }
            if (!sync_directory(j, path) ||
                !record_file(j, path, &info, SG_RECOVERY_PUBLISH_READY)) break;
            proof = TRUE;
            GError *close_error = NULL;
            gboolean closed = g_close(fd, &close_error);
            fd = -1;
            if (!closed) {
                fail_job(j, FALSE, FALSE, close_error != NULL ?
                         close_error->message : "Cannot close segmented partial");
                g_clear_error(&close_error);
                break;
            }
            g_mutex_lock(&j->lock);
            gboolean stopped = j->stop;
            g_mutex_unlock(&j->lock);
            if (stopped) break;
            if (!identity_matches(path, device, inode) || link(path, j->destination) != 0) {
                fail_job(j, FALSE, FALSE, "Cannot publish segmented file without overwriting");
                break;
            }
            published = TRUE;
            if (!sync_directory(j, j->destination)) keep = TRUE;
            break;
        }

        if (g_queue_is_empty(&j->queue)) {
            g_cond_wait(&j->changed, &j->lock);
            g_mutex_unlock(&j->lock);
            continue;
        }
        Chunk *c = g_queue_pop_head(&j->queue);
        g_mutex_unlock(&j->lock);
        gboolean wrote = write_chunk(j, fd, c);
        g_mutex_lock(&j->lock);
        if (wrote) c->segment->written += (guint64) c->size;
        c->segment->pending--;
        j->buffered -= c->size;
        j->chunks--;
        gboolean resume = FALSE;
        for (guint i = 0; i < j->count; i++)
            if (j->segments[i].paused_needed > 0) resume = TRUE;
        g_mutex_unlock(&j->lock);
        chunk_free(c);
        if (resume) wake_owner(j);
        if (!wrote) break;
    }

finished:
    if (fd >= 0) (void) g_close(fd, NULL);
    g_mutex_lock(&j->lock);
    gboolean preserve = owned && !published && j->failure == NULL && !j->cancel_requested &&
        (j->pause_requested || (j->shutdown_requested && j->options.recovery != NULL)) &&
        (j->mask != 0 || proof);
    if (preserve) {
        keep = TRUE;
        if (j->pause_requested) j->output = new_token(path, j->etag, j->effective_url,
                                     j->total, j->count, j->mask, device, inode);
    }
    g_mutex_unlock(&j->lock);
    if (owned && !keep && identity_matches(path, device, inode)) {
        if (g_unlink(path) == 0) (void) sync_directory(j, path);
        else if (errno != ENOENT) g_warning("Cannot remove segmented partial: %s", g_strerror(errno));
    }
    if (!published && !keep) (void) clear_record(j);
    g_free(path);
    g_mutex_lock(&j->lock);
    while (!g_queue_is_empty(&j->queue)) chunk_free(g_queue_pop_head(&j->queue));
    j->buffered = 0;
    j->chunks = 0;
    j->success = published;
    j->worker_done = TRUE;
    g_mutex_unlock(&j->lock);
    wake_owner(j);
    return NULL;
}

static guint64
progress_locked(SgSegmentJob *j)
{
    if (!j->writer_started) return sg_segment_resume_bytes(j->input);
    guint64 bytes = 0;
    for (guint i = 0; i < j->count; i++) bytes += j->segments[i].written;
    return bytes;
}

static void
emit_progress(SgSegmentJob *j)
{
    if (j->closing || j->options.on_progress == NULL) return;
    g_mutex_lock(&j->lock);
    SgJobProgress p = { .written_bytes = progress_locked(j),
        .total_bytes = j->total, .buffered_bytes = j->buffered,
        .backpressure_pauses = j->pause_count };
    g_mutex_unlock(&j->lock);
    gint64 now = g_get_monotonic_time();
    if (now > j->last_tick && p.written_bytes >= j->last_progress) {
        gdouble rate = (gdouble) (p.written_bytes - j->last_progress) *
            (gdouble) G_USEC_PER_SEC / (gdouble) (now - j->last_tick);
        p.speed_bytes_sec = rate >= (gdouble) G_MAXUINT64 ? G_MAXUINT64 : (guint64) rate;
    }
    j->last_tick = now;
    j->last_progress = p.written_bytes;
    j->notifying = TRUE;
    j->options.on_progress(&p, j->options.user_data);
    j->notifying = FALSE;
}

static gboolean
progress_tick(gpointer data)
{
    SgSegmentJob *j = data;
    if (j->closing || j->delivered) return G_SOURCE_REMOVE;
    emit_progress(j);
    /* Also wakes delayed segment retries without a busy polling timer. */
    wake_owner(j);
    return G_SOURCE_CONTINUE;
}

static void
start_probe(SgSegmentJob *j)
{
    j->probe_started = TRUE;
    SgNetworkRequest request = { .url = j->url, .timeout_ms = j->options.timeout_ms,
        .on_done = probe_done, .on_data = probe_data, .on_headers = probe_headers,
        .user_data = j, .bounded_range = TRUE, .range_start = 0, .range_end = 0,
        .if_range = j->input != NULL ? j->input->etag : NULL };
    GError *error = NULL;
    j->probe_id = sg_network_get(j->network, &request, &error);
    if (j->probe_id == 0) {
        fail_job(j, TRUE, FALSE, error != NULL ? error->message : "Cannot start range probe");
        g_clear_error(&error);
    }
}

static void
start_writer(SgSegmentJob *j)
{
    SgSegmentRange ranges[SG_SEGMENTS_MAX];
    if (!sg_segment_plan(j->total, j->count, ranges)) {
        fail_job(j, TRUE, FALSE, "Cannot partition file");
        return;
    }
    j->mask = j->input != NULL ? j->input->mask : 0;
    for (guint i = 0; i < j->count; i++) {
        Segment *s = &j->segments[i];
        s->job = j;
        s->index = i;
        s->range = ranges[i];
        if ((j->mask & (1U << i)) != 0) {
            s->written = (guint64) (s->range.end - s->range.start + 1);
            s->accepted = s->written;
            s->state = SEG_COMPLETE;
        } else s->state = SEG_READY;
    }
    j->writer_started = TRUE;
    GError *error = NULL;
    j->writer = g_thread_try_new("swiftget-segment-writer", writer_main, j, &error);
    if (j->writer == NULL) {
        j->writer_started = FALSE;
        fail_job(j, FALSE, FALSE, error != NULL ? error->message : "Cannot start segment writer");
        g_clear_error(&error);
    }
}

static void
launch_segment(SgSegmentJob *j, Segment *s)
{
    SgNetworkRequest request = { .url = j->url, .timeout_ms = j->options.timeout_ms,
        .on_headers = segment_headers, .on_chunk = segment_chunk, .on_done = segment_done,
        .user_data = s, .bounded_range = TRUE, .range_start = s->range.start,
        .range_end = s->range.end, .if_range = j->etag };
    GError *error = NULL;
    s->id = sg_network_get(j->network, &request, &error);
    if (s->id == 0) {
        fail_job(j, FALSE, FALSE, error != NULL ? error->message : "Cannot start segment request");
        g_clear_error(&error);
    }
}

static gboolean
cancel_handles(SgSegmentJob *j)
{
    if (j->probe_id != 0) (void) sg_network_cancel(j->network, j->probe_id, NULL);
    for (guint i = 0; i < j->count; i++)
        if (j->segments[i].id != 0) (void) sg_network_cancel(j->network, j->segments[i].id, NULL);
    if (j->probe_id != 0) return FALSE;
    for (guint i = 0; i < j->count; i++) if (j->segments[i].id != 0) return FALSE;
    return TRUE;
}

static gboolean
owner_event(gpointer data)
{
    SgSegmentJob *j = data;
    g_return_val_if_fail(j->owner == g_thread_self(), G_SOURCE_REMOVE);
    g_atomic_int_set(&j->pending_event, 0);
    if (j->closing || j->delivered) return G_SOURCE_REMOVE;
    g_mutex_lock(&j->lock);
    gboolean stop = j->stop;
    g_mutex_unlock(&j->lock);
    if (!stop && !j->probe_started) start_probe(j);
    if (!stop && j->probe_done && j->probe_headers && !j->writer_started) {
        g_mutex_lock(&j->lock);
        stop = j->stop;
        g_mutex_unlock(&j->lock);
        if (!stop) start_writer(j);
    }

    guint active = 0;
    for (guint i = 0; i < j->count; i++) if (j->segments[i].id != 0) active++;
    for (guint i = 0; j->writer_started && i < j->count; i++) {
        Segment *s = &j->segments[i];
        g_mutex_lock(&j->lock);
        gboolean start = !j->stop && j->ready && s->state == SEG_READY &&
            s->due <= g_get_monotonic_time() && active < j->options.max_parallel;
        gboolean unpause = !j->stop && s->id != 0 && s->paused_needed > 0 &&
            s->paused_needed <= BUFFER_LIMIT - j->buffered && j->chunks < CHUNK_LIMIT;
        if (start) s->state = SEG_ACTIVE;
        if (unpause) s->paused_needed = 0;
        g_mutex_unlock(&j->lock);
        if (start) {
            launch_segment(j, s);
            if (s->id != 0) active++;
        } else if (unpause) {
            GError *error = NULL;
            if (!sg_network_unpause(j->network, s->id, &error)) {
                fail_job(j, FALSE, FALSE, error != NULL ? error->message : "Cannot unpause segment");
                g_clear_error(&error);
            }
        }
    }
    g_mutex_lock(&j->lock);
    stop = j->stop;
    g_mutex_unlock(&j->lock);
    if (stop) {
        if (!cancel_handles(j)) return G_SOURCE_CONTINUE;
        if (!j->writer_started && !j->worker_done) {
            if (j->pause_requested && !j->cancel_requested && j->failure == NULL) {
                j->output = j->input;
                j->input = NULL;
            } else {
                sg_segment_resume_free(j->input);
                j->input = NULL;
                (void) clear_record(j);
            }
            j->worker_done = TRUE;
        }
    }

    g_mutex_lock(&j->lock);
    gboolean done = j->worker_done && j->probe_id == 0;
    for (guint i = 0; done && i < j->count; i++) if (j->segments[i].id != 0) done = FALSE;
    SgJobResult result = { .success = j->success, .destination = j->destination,
        .message = j->success ? "Segmented download completed" :
            j->failure != NULL ? j->failure : j->cancel_requested ? "Download cancelled" : "Paused",
        .written_bytes = progress_locked(j), .total_bytes = j->total,
        .peak_buffered_bytes = j->peak, .backpressure_pauses = j->pause_count,
        .outcome = j->success ? SG_JOB_COMPLETED : j->cancel_requested ? SG_JOB_CANCELLED :
            j->failure != NULL ? SG_JOB_FAILED : j->pause_requested ? SG_JOB_PAUSED : SG_JOB_FAILED,
        .restart_required = j->fallback, .recovery_failed = j->recovery_failed };
    g_mutex_unlock(&j->lock);
    if (done) {
        j->delivered = TRUE;
        if (j->timer != NULL) g_source_destroy(j->timer);
        emit_progress(j);
        j->notifying = TRUE;
        j->options.on_done(&result, j->options.user_data);
        j->notifying = FALSE;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

SgSegmentJob *
sg_segment_job_start(SgNetwork *network, GMainContext *context,
                     const SgSegmentJobOptions *options, GError **error)
{
    if (network == NULL || options == NULL || options->url == NULL ||
        options->destination == NULL || options->on_done == NULL ||
        options->max_parallel < 2 || options->max_parallel > SG_SEGMENTS_MAX ||
        options->max_retries > 10 || options->timeout_ms < 0 || options->min_file_size < 0 ||
        (options->recovery != NULL && options->recovery_id <= 0)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid segmented download options");
        return NULL;
    }
    SgSegmentJob *j = g_new0(SgSegmentJob, 1);
    j->network = network;
    j->context = context != NULL ? g_main_context_ref(context) : g_main_context_ref_thread_default();
    j->owner = g_thread_ref(g_thread_self());
    j->options = *options;
    if (j->options.min_file_size == 0) j->options.min_file_size = SG_SEGMENT_DEFAULT_THRESHOLD;
    j->url = g_strdup(options->url);
    j->destination = g_canonicalize_filename(options->destination, NULL);
    j->total = sg_segment_resume_total(options->resume != NULL ? *options->resume : NULL);
    j->last_tick = g_get_monotonic_time();
    g_mutex_init(&j->lock);
    g_cond_init(&j->changed);
    g_queue_init(&j->queue);
    j->events = g_source_new(&source_funcs, sizeof(SegmentSource));
    ((SegmentSource *) j->events)->job = j;
    g_source_set_callback(j->events, owner_event, j, NULL);
    g_source_attach(j->events, j->context);
    j->timer = g_timeout_source_new(200);
    g_source_set_callback(j->timer, progress_tick, j, NULL);
    g_source_attach(j->timer, j->context);
    if (options->resume != NULL) {
        j->input = *options->resume;
        *options->resume = NULL;
    }
    wake_owner(j);
    return j;
}

static gboolean
interrupt_job(SgSegmentJob *j, gboolean pause)
{
    g_return_val_if_fail(j != NULL && j->owner == g_thread_self() &&
                        !j->notifying && !j->closing && !j->delivered, FALSE);
    g_mutex_lock(&j->lock);
    gboolean allowed = !j->finalizing && !j->worker_done &&
        (!j->stop || (!pause && j->pause_requested && !j->cancel_requested));
    if (allowed) {
        j->pause_requested = pause;
        j->cancel_requested = !pause;
        j->stop = TRUE;
        g_cond_signal(&j->changed);
    }
    g_mutex_unlock(&j->lock);
    if (allowed) wake_owner(j);
    return allowed;
}

gboolean sg_segment_job_pause(SgSegmentJob *j) { return interrupt_job(j, TRUE); }
gboolean sg_segment_job_cancel(SgSegmentJob *j) { return interrupt_job(j, FALSE); }

void
sg_segment_job_counts(SgSegmentJob *j, guint *total, guint *completed, guint *retries)
{
    g_return_if_fail(j != NULL);
    g_mutex_lock(&j->lock);
    if (j->writer_started) {
        if (total != NULL) *total = j->count;
        if (completed != NULL) *completed = sg_segment_mask_count(j->mask);
    } else {
        sg_segment_resume_counts(j->input != NULL ? j->input : j->output, total, completed);
    }
    if (retries != NULL) *retries = j->retries;
    g_mutex_unlock(&j->lock);
}

SgSegmentResume *
sg_segment_job_take_resume(SgSegmentJob *j)
{
    g_return_val_if_fail(j != NULL && j->delivered && !j->notifying, NULL);
    return g_steal_pointer(&j->output);
}

static void
destroy_source(GSource *source)
{
    if (source != NULL) {
        g_source_destroy(source);
        g_source_unref(source);
    }
}

void
sg_segment_job_free(SgSegmentJob *j)
{
    if (j == NULL) return;
    g_return_if_fail(j->owner == g_thread_self() && !j->notifying);
    j->closing = TRUE;
    g_mutex_lock(&j->lock);
    j->shutdown_requested = !j->cancel_requested;
    j->stop = TRUE;
    g_cond_signal(&j->changed);
    g_mutex_unlock(&j->lock);
    /* cancellation invokes callbacks synchronously on this owner thread */
    if (!cancel_handles(j)) {
        g_warning("Cannot detach segmented transfer during shutdown");
        return;
    }
    if (j->writer != NULL) g_thread_join(j->writer);
    if (j->writer_started || (j->options.recovery != NULL && !j->cancel_requested && j->failure == NULL))
        sg_segment_resume_release(j->input);
    else sg_segment_resume_free(j->input);
    if (j->options.recovery != NULL && !j->cancel_requested) sg_segment_resume_release(j->output);
    else sg_segment_resume_free(j->output);
    destroy_source(j->events);
    destroy_source(j->timer);
    g_free(j->url); g_free(j->destination); g_free(j->etag);
    g_free(j->effective_url); g_free(j->failure);
    g_cond_clear(&j->changed); g_mutex_clear(&j->lock);
    g_main_context_unref(j->context);
    g_thread_unref(j->owner);
    g_free(j);
}

#else /* Windows keeps the previously tested single-stream job in M7. */
SgSegmentJob *sg_segment_job_start(SgNetwork *n, GMainContext *c,
    const SgSegmentJobOptions *o, GError **e)
{
    (void)n; (void)c; (void)o;
    g_set_error_literal(e, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        "Segmented writer is not enabled on Windows in M7");
    return NULL;
}
void sg_segment_job_free(SgSegmentJob *j) { (void)j; }
gboolean sg_segment_job_pause(SgSegmentJob *j) { (void)j; return FALSE; }
gboolean sg_segment_job_cancel(SgSegmentJob *j) { (void)j; return FALSE; }
void sg_segment_job_counts(SgSegmentJob *j, guint *t, guint *c, guint *r)
{ (void)j; if(t)*t=0; if(c)*c=0; if(r)*r=0; }
SgSegmentResume *sg_segment_job_take_resume(SgSegmentJob *j) { (void)j; return NULL; }
SgSegmentResume *sg_segment_resume_from_record(const SgRecoveryRecord *r) { (void)r; return NULL; }
guint64 sg_segment_resume_bytes(const SgSegmentResume *r) { (void)r; return 0; }
gint64 sg_segment_resume_total(const SgSegmentResume *r) { (void)r; return -1; }
void sg_segment_resume_counts(const SgSegmentResume *r,guint *t,guint *c)
{ (void)r; if(t)*t=0; if(c)*c=0; }
void sg_segment_resume_free(SgSegmentResume *r) { (void)r; }
void sg_segment_resume_release(SgSegmentResume *r) { (void)r; }
#endif
