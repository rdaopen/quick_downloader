#define G_LOG_DOMAIN "SwiftGet-Recovery"
#ifndef _WIN32
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
#endif

#include "swiftget/sg_recovery.h"
#include "swiftget/sg_repository.h"
#include "swiftget/sg_network.h"
#include "swiftget/sg_segment_plan.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#ifndef G_OS_WIN32
#include <unistd.h>
#include <sys/stat.h>
#include <sys/file.h>
#endif

struct SgRecovery {
    sqlite3 *db;
    GMutex lock;
    gint lock_fd;
    gchar *directory_column;
};

static void
database_error(SgRecovery *s, GError **error, const gchar *what)
{
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: %s", what,
                s->db != NULL ? sqlite3_errmsg(s->db) : "SQLite unavailable");
}

static gboolean
exec_sql(SgRecovery *s, const gchar *sql, GError **error)
{
    if (sqlite3_exec(s->db, sql, NULL, NULL, NULL) != SQLITE_OK) {
        database_error(s, error, "Recovery database operation failed");
        return FALSE;
    }
    return TRUE;
}

static gchar *
detect_destination_column(SgRecovery *s, GError **error)
{
    sqlite3_stmt *q = NULL;
    if (sqlite3_prepare_v2(s->db, "PRAGMA table_info(downloads)", -1, &q, NULL)
        != SQLITE_OK) {
        database_error(s, error, "Cannot inspect downloads schema");
        return NULL;
    }
    /* Only these fixed identifiers can be interpolated in the query.
     * M2 used the directory as the fourth insert argument. */
    const gchar *candidates[] = { "destination", "directory", "destination_dir",
        "download_dir", "save_directory", "save_dir", "directory_path", NULL };
    gchar *found = NULL;
    gint step;
    while ((step = sqlite3_step(q)) == SQLITE_ROW) {
        const gchar *name = (const gchar *) sqlite3_column_text(q, 1);
        for (guint i = 0; candidates[i] != NULL; i++) {
            if (g_strcmp0(name, candidates[i]) == 0 && found == NULL)
                found = g_strdup(candidates[i]);
        }
    }
    sqlite3_finalize(q);
    if (step != SQLITE_DONE) {
        g_free(found);
        database_error(s, error, "Cannot inspect downloads columns");
        return NULL;
    }
    if (found == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
            "Cannot identify M2 downloads directory column; check the repository schema");
    }
    return found;
}

SgRecovery *
sg_recovery_open(const gchar *database_path, GError **error)
{
#ifdef G_OS_WIN32
    (void) database_path;
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        "Persistent recovery is currently a POSIX feature");
    return NULL;
#else
    if (database_path == NULL || *database_path == '\0' ||
        g_strcmp0(database_path, ":memory:") == 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "A persistent history database path is required");
        return NULL;
    }
    gchar *canonical = realpath(database_path, NULL);
    if (canonical == NULL) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "Cannot resolve existing database: %s", g_strerror(errno));
        return NULL;
    }
    SgRecovery *s = g_new0(SgRecovery, 1);
    g_mutex_init(&s->lock);
    s->lock_fd = -1;
    gchar *lock_path = g_strconcat(canonical, ".swiftget.lock", NULL);
    s->lock_fd = g_open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    g_free(lock_path);
    struct stat info;
    if (s->lock_fd < 0 || fstat(s->lock_fd, &info) != 0 ||
        !S_ISREG(info.st_mode) || flock(s->lock_fd, LOCK_EX | LOCK_NB) != 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                            "Cannot acquire database recovery lock (another SwiftGet may be running)");
        free(canonical);
        sg_recovery_close(s);
        return NULL;
    }
    gint result = sqlite3_open_v2(canonical, &s->db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
    free(canonical);
    if (result != SQLITE_OK) {
        database_error(s, error, "Cannot open recovery database");
        sg_recovery_close(s);
        return NULL;
    }
    sqlite3_busy_timeout(s->db, 3000);
    if (!exec_sql(s, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL;", error) ||
        !exec_sql(s,
            "CREATE TABLE IF NOT EXISTS swiftget_recovery_v1("
            "download_id INTEGER PRIMARY KEY REFERENCES downloads(id) ON DELETE CASCADE,"
            "url TEXT NOT NULL, destination TEXT NOT NULL,"
            "partial_path TEXT, etag TEXT, effective_url TEXT, device TEXT, inode TEXT,"
            "durable_bytes INTEGER NOT NULL DEFAULT 0 CHECK(durable_bytes>=0),"
            "total_bytes INTEGER NOT NULL DEFAULT -1,"
            "phase INTEGER NOT NULL DEFAULT 0 CHECK(phase IN (0,1,2)),"
            "cancel_intent INTEGER NOT NULL DEFAULT 0 CHECK(cancel_intent IN (0,1)))",
            error) ||
        !exec_sql(s,
            "CREATE TABLE IF NOT EXISTS swiftget_segment_sets_v1("
            "download_id INTEGER PRIMARY KEY REFERENCES swiftget_recovery_v1(download_id) ON DELETE CASCADE,"
            "segment_count INTEGER NOT NULL CHECK(segment_count BETWEEN 2 AND 8),"
            "completed_mask INTEGER NOT NULL DEFAULT 0 CHECK(completed_mask>=0 AND completed_mask < (1 << segment_count)))",
            error)) {
        sg_recovery_close(s);
        return NULL;
    }
    s->directory_column = detect_destination_column(s, error);
    if (s->directory_column == NULL) {
        sg_recovery_close(s);
        return NULL;
    }
    return s;
#endif
}

void
sg_recovery_close(SgRecovery *s)
{
    if (s == NULL) return;
    if (s->db != NULL) sqlite3_close(s->db);
#ifndef G_OS_WIN32
    if (s->lock_fd >= 0) {
        (void) flock(s->lock_fd, LOCK_UN);
        (void) g_close(s->lock_fd, NULL);
    }
#endif
    g_free(s->directory_column);
    g_mutex_clear(&s->lock);
    g_free(s);
}

/* Always prepare/bind/step/finalize under the store mutex; no statement
 * remains open across calls. SQLite owns copied string bindings. */
static gboolean
prepare(SgRecovery *s, const gchar *sql, sqlite3_stmt **query, GError **error)
{
    if (sqlite3_prepare_v2(s->db, sql, -1, query, NULL) != SQLITE_OK) {
        database_error(s, error, "Recovery SQL prepare failed");
        return FALSE;
    }
    return TRUE;
}

static gboolean
bind_text(sqlite3_stmt *q, gint n, const gchar *value)
{
    return sqlite3_bind_text(q, n, value, -1, SQLITE_TRANSIENT) == SQLITE_OK;
}

static gboolean
finish_update(SgRecovery *s, sqlite3_stmt *q, gboolean bound,
              gboolean must_exist, GError **error)
{
    gboolean ok = bound && sqlite3_step(q) == SQLITE_DONE;
    if (ok && must_exist && sqlite3_changes(s->db) != 1) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                            "Recovery record is missing");
        ok = FALSE;
    } else if (!ok) {
        database_error(s, error, "Recovery statement failed");
    }
    sqlite3_finalize(q);
    return ok;
}

gboolean
sg_recovery_track(SgRecovery *s, gint64 id, const gchar *url,
                  const gchar *destination, GError **error)
{
    g_return_val_if_fail(s != NULL && id > 0 && url != NULL && destination != NULL, FALSE);
    g_mutex_lock(&s->lock);
    sqlite3_stmt *q = NULL;
    gboolean ok = prepare(s, "INSERT INTO swiftget_recovery_v1(download_id,url,destination)"
        " VALUES(?1,?2,?3) ON CONFLICT(download_id) DO UPDATE SET"
        " url=excluded.url,destination=excluded.destination", &q, error);
    if (ok) ok = finish_update(s, q, sqlite3_bind_int64(q, 1, id) == SQLITE_OK &&
        bind_text(q, 2, url) && bind_text(q, 3, destination), TRUE, error);
    g_mutex_unlock(&s->lock);
    return ok;
}

gboolean
sg_recovery_checkpoint(SgRecovery *s, gint64 id,
    const gchar *partial_path, const gchar *etag, const gchar *effective_url,
    const gchar *device, const gchar *inode, guint64 bytes, gint64 total,
    SgRecoveryPhase phase, GError **error)
{
    g_return_val_if_fail(s != NULL, FALSE);
    if (id <= 0 || partial_path == NULL || device == NULL || inode == NULL ||
        bytes > G_MAXINT64 || total < -1 || (total >= 0 && bytes > (guint64) total) ||
        (phase != SG_RECOVERY_PREFIX && phase != SG_RECOVERY_PUBLISH_READY) ||
        (phase == SG_RECOVERY_PUBLISH_READY && (total < 0 || bytes != (guint64) total))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid recovery checkpoint");
        return FALSE;
    }
    g_mutex_lock(&s->lock);
    sqlite3_stmt *q = NULL;
    gboolean ok = prepare(s, "UPDATE swiftget_recovery_v1 SET partial_path=?2,"
        "etag=?3,effective_url=?4,device=?5,inode=?6,durable_bytes=?7,total_bytes=?8,"
        "phase=?9 WHERE download_id=?1", &q, error);
    if (ok) ok = finish_update(s, q,
        sqlite3_bind_int64(q, 1, id) == SQLITE_OK && bind_text(q, 2, partial_path) &&
        bind_text(q, 3, etag) && bind_text(q, 4, effective_url) &&
        bind_text(q, 5, device) && bind_text(q, 6, inode) &&
        sqlite3_bind_int64(q, 7, (gint64) bytes) == SQLITE_OK &&
        sqlite3_bind_int64(q, 8, total) == SQLITE_OK &&
        sqlite3_bind_int(q, 9, phase) == SQLITE_OK, TRUE, error);
    g_mutex_unlock(&s->lock);
    return ok;
}

static gboolean
update_by_id(SgRecovery *s, const gchar *sql, gint64 id,
             gboolean must_exist, GError **error)
{
    g_mutex_lock(&s->lock);
    sqlite3_stmt *q = NULL;
    gboolean ok = prepare(s, sql, &q, error);
    if (ok) ok = finish_update(s, q, sqlite3_bind_int64(q, 1, id) == SQLITE_OK,
                              must_exist, error);
    g_mutex_unlock(&s->lock);
    return ok;
}

gboolean
sg_recovery_clear_checkpoint(SgRecovery *s, gint64 id, GError **error)
{
    /* Removing the set before clearing its zero-byte ownership record is
     * crash safe: a parent without a set never qualifies as a sparse resume. */
    if (!update_by_id(s, "DELETE FROM swiftget_segment_sets_v1 WHERE download_id=?1",
                      id, FALSE, error)) return FALSE;
    return update_by_id(s, "UPDATE swiftget_recovery_v1 SET partial_path=NULL,"
        "etag=NULL,effective_url=NULL,device=NULL,inode=NULL,durable_bytes=0,"
        "total_bytes=-1,phase=0 WHERE download_id=?1", id, TRUE, error);
}

gboolean
sg_recovery_segment_init(SgRecovery *s, gint64 id, guint count, GError **error)
{
    if (s == NULL || id <= 0 || count < 2 || count > SG_SEGMENTS_MAX) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid segment set");
        return FALSE;
    }
    g_mutex_lock(&s->lock);
    sqlite3_stmt *q = NULL;
    gboolean ok = prepare(s, "INSERT INTO swiftget_segment_sets_v1(download_id,segment_count,completed_mask)"
        " VALUES(?1,?2,0) ON CONFLICT(download_id) DO UPDATE SET segment_count=excluded.segment_count,"
        "completed_mask=0", &q, error);
    if (ok) ok = finish_update(s, q, sqlite3_bind_int64(q, 1, id) == SQLITE_OK &&
        sqlite3_bind_int(q, 2, (gint) count) == SQLITE_OK, TRUE, error);
    g_mutex_unlock(&s->lock);
    return ok;
}

gboolean
sg_recovery_segment_complete(SgRecovery *s, gint64 id, guint index, GError **error)
{
    if (s == NULL || id <= 0 || index >= SG_SEGMENTS_MAX) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid segment index");
        return FALSE;
    }
    g_mutex_lock(&s->lock);
    sqlite3_stmt *q = NULL;
    gboolean ok = prepare(s, "UPDATE swiftget_segment_sets_v1 SET completed_mask=completed_mask | ?2"
        " WHERE download_id=?1 AND segment_count>?3", &q, error);
    if (ok) ok = finish_update(s, q, sqlite3_bind_int64(q, 1, id) == SQLITE_OK &&
        sqlite3_bind_int(q, 2, (gint) (1U << index)) == SQLITE_OK &&
        sqlite3_bind_int(q, 3, (gint) index) == SQLITE_OK, TRUE, error);
    g_mutex_unlock(&s->lock);
    return ok;
}

gboolean
sg_recovery_set_cancel_intent(SgRecovery *s, gint64 id, GError **error)
{
    return update_by_id(s, "UPDATE swiftget_recovery_v1 SET cancel_intent=1"
                         " WHERE download_id=?1", id, TRUE, error);
}

gboolean
sg_recovery_forget(SgRecovery *s, gint64 id, GError **error)
{
    return update_by_id(s, "DELETE FROM swiftget_recovery_v1 WHERE download_id=?1",
                        id, FALSE, error);
}

static gchar *
column_text(sqlite3_stmt *q, gint i)
{
    return g_strdup((const gchar *) sqlite3_column_text(q, i));
}

void
sg_recovery_record_free(SgRecoveryRecord *r)
{
    if (r == NULL) return;
    g_free(r->url);
    g_free(r->destination);
    g_free(r->partial_path);
    g_free(r->etag);
    g_free(r->effective_url);
    g_free(r->device);
    g_free(r->inode);
    g_free(r);
}

GPtrArray *
sg_recovery_load(SgRecovery *s, GError **error)
{
    g_mutex_lock(&s->lock);
    /* Include terminal journal rows left behind by a crash between history
     * commit and cleanup, but do not load ordinary terminal history. */
    gchar *sql = g_strdup_printf(
        "SELECT d.id,d.status,d.url,d.filename,d.\"%s\","
        "r.destination,r.partial_path,r.etag,r.effective_url,r.device,r.inode,"
        "r.durable_bytes,r.total_bytes,r.phase,r.cancel_intent,s.segment_count,s.completed_mask "
        "FROM downloads d LEFT JOIN swiftget_recovery_v1 r ON r.download_id=d.id "
        "LEFT JOIN swiftget_segment_sets_v1 s ON s.download_id=d.id "
        "WHERE d.status IN (?1,?2,?3,?4,?5) OR r.download_id IS NOT NULL "
        "ORDER BY d.id", s->directory_column);
    sqlite3_stmt *q = NULL;
    gboolean ok = prepare(s, sql, &q, error);
    g_free(sql);
    GPtrArray *records = NULL;
    if (!ok) goto end;
    if (sqlite3_bind_int(q, 1, SG_DOWNLOAD_QUEUED) != SQLITE_OK ||
        sqlite3_bind_int(q, 2, SG_DOWNLOAD_PREPARING) != SQLITE_OK ||
        sqlite3_bind_int(q, 3, SG_DOWNLOAD_DOWNLOADING) != SQLITE_OK ||
        sqlite3_bind_int(q, 4, SG_DOWNLOAD_PAUSING) != SQLITE_OK ||
        sqlite3_bind_int(q, 5, SG_DOWNLOAD_PAUSED) != SQLITE_OK) {
        database_error(s, error, "Cannot bind recovery query");
        goto end;
    }
    records = g_ptr_array_new_with_free_func((GDestroyNotify) sg_recovery_record_free);
    gint step;
    while ((step = sqlite3_step(q)) == SQLITE_ROW) {
        /* Bound startup memory and require an explicit fix if legacy queue is huge. */
        if (records->len >= 1024U) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                                "Recovery exceeds 1024 tracked records");
            g_clear_pointer(&records, g_ptr_array_unref);
            goto end;
        }
        SgRecoveryRecord *r = g_new0(SgRecoveryRecord, 1);
        r->id = sqlite3_column_int64(q, 0);
        r->status = sqlite3_column_int(q, 1);
        r->url = column_text(q, 2);
        r->destination = column_text(q, 5);
        if (r->destination == NULL) {
            gchar *filename = column_text(q, 3);
            gchar *dir = column_text(q, 4);
            gchar *base = filename != NULL ? g_path_get_basename(filename) : NULL;
            if (dir != NULL && g_path_is_absolute(dir) && base != NULL &&
                g_strcmp0(base, filename) == 0 && *base != '\0' &&
                g_strcmp0(base, ".") != 0 && g_strcmp0(base, "..") != 0 &&
                !g_path_is_absolute(base)) {
                r->destination = g_build_filename(dir, filename, NULL);
            }
            g_free(base); g_free(filename); g_free(dir);
        }
        r->partial_path = column_text(q, 6);
        r->etag = column_text(q, 7);
        r->effective_url = column_text(q, 8);
        r->device = column_text(q, 9);
        r->inode = column_text(q, 10);
        gint64 bytes = sqlite3_column_int64(q, 11);
        r->bytes = bytes >= 0 ? (guint64) bytes : G_MAXUINT64;
        r->total = sqlite3_column_type(q, 12) == SQLITE_NULL ? -1 : sqlite3_column_int64(q, 12);
        r->phase = (SgRecoveryPhase) sqlite3_column_int(q, 13);
        r->cancel_intent = sqlite3_column_int(q, 14) != 0;
        r->segment_count = (guint) sqlite3_column_int(q, 15);
        r->segment_mask = (guint) sqlite3_column_int(q, 16);
        g_ptr_array_add(records, r);
    }
    if (step != SQLITE_DONE) {
        database_error(s, error, "Cannot load recovery rows");
        g_clear_pointer(&records, g_ptr_array_unref);
    }

end:
    if (q != NULL) sqlite3_finalize(q);
    g_mutex_unlock(&s->lock);
    return records;
}

#ifndef G_OS_WIN32
static gboolean
identity_matches(const SgRecoveryRecord *r, const gchar *path, struct stat *info)
{
    if (path == NULL || r->device == NULL || r->inode == NULL ||
        lstat(path, info) != 0 || !S_ISREG(info->st_mode) || info->st_size < 0)
        return FALSE;
    gchar *device = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info->st_dev);
    gchar *inode = g_strdup_printf("%" G_GUINT64_FORMAT, (guint64) info->st_ino);
    gboolean matches = strcmp(device, r->device) == 0 && strcmp(inode, r->inode) == 0;
    g_free(device); g_free(inode);
    return matches;
}

static gboolean
safe_partial_path(const SgRecoveryRecord *r)
{
    if (r->destination == NULL || r->partial_path == NULL ||
        !g_path_is_absolute(r->destination) || !g_path_is_absolute(r->partial_path) ||
        g_strcmp0(r->destination, r->partial_path) == 0) return FALSE;
    gchar *destdir = g_path_get_dirname(r->destination);
    gchar *partdir = g_path_get_dirname(r->partial_path);
    gchar *base = g_path_get_basename(r->partial_path);
    gboolean result = g_str_equal(destdir, partdir) &&
        g_str_has_prefix(base, ".swiftget-part-") &&
        strlen(base) == strlen(".swiftget-part-") + 6;
    g_free(destdir); g_free(partdir); g_free(base);
    return result;
}
#endif

gboolean
sg_recovery_owned_partial(const SgRecoveryRecord *r)
{
#ifdef G_OS_WIN32
    (void) r;
    return FALSE;
#else
    struct stat info;
    return r != NULL && safe_partial_path(r) && identity_matches(r, r->partial_path, &info);
#endif
}

gboolean
sg_recovery_valid_prefix(const SgRecoveryRecord *r)
{
#ifdef G_OS_WIN32
    (void) r;
    return FALSE;
#else
    struct stat info;
    return r != NULL && r->phase == SG_RECOVERY_PREFIX && r->segment_count == 0 && r->bytes > 0 &&
        r->total > 0 && r->bytes < (guint64) r->total &&
        sg_network_strong_etag(r->etag) && r->effective_url != NULL &&
        *r->effective_url != '\0' && safe_partial_path(r) &&
        identity_matches(r, r->partial_path, &info) &&
        (guint64) info.st_size >= r->bytes && (guint64) info.st_size <= (guint64) r->total;
#endif
}

gboolean
sg_recovery_valid_segments(const SgRecoveryRecord *r)
{
#ifdef G_OS_WIN32
    (void) r;
    return FALSE;
#else
    struct stat info;
    SgSegmentRange ranges[SG_SEGMENTS_MAX];
    return r != NULL && r->phase == SG_RECOVERY_PREFIX && r->bytes == 0 &&
        sg_segment_plan(r->total, r->segment_count, ranges) &&
        r->segment_mask < (1U << r->segment_count) &&
        sg_network_strong_etag(r->etag) && r->effective_url != NULL &&
        *r->effective_url != '\0' && safe_partial_path(r) &&
        identity_matches(r, r->partial_path, &info) && info.st_size == r->total;
#endif
}

void
sg_recovery_discard_partial(const SgRecoveryRecord *r)
{
    if (sg_recovery_owned_partial(r) && g_unlink(r->partial_path) != 0 && errno != ENOENT)
        g_warning("Cannot remove recorded partial: %s", g_strerror(errno));
}

gboolean
sg_recovery_sync_parent(const gchar *path, GError **error)
{
#ifdef G_OS_WIN32
    (void) path; (void) error;
    return TRUE;
#else
    gchar *dir = g_path_get_dirname(path);
    gint fd = g_open(dir, O_RDONLY | O_DIRECTORY, 0);
    g_free(dir);
    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "Cannot open download directory: %s", g_strerror(errno));
        return FALSE;
    }
    gint result;
    do { result = fsync(fd); } while (result != 0 && errno == EINTR);
    gint saved = errno;
    (void) g_close(fd, NULL);
    if (result != 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                    "Cannot synchronize download directory: %s", g_strerror(saved));
        return FALSE;
    }
    return TRUE;
#endif
}

gboolean
sg_recovery_reconcile_publication(const SgRecoveryRecord *r, GError **error)
{
#ifdef G_OS_WIN32
    (void) r; (void) error;
    return FALSE;
#else
    if (r == NULL || r->phase != SG_RECOVERY_PUBLISH_READY || r->total < 0 ||
        r->bytes != (guint64) r->total || !safe_partial_path(r)) return FALSE;
    struct stat info;
    if (identity_matches(r, r->destination, &info) && (guint64) info.st_size == r->bytes) {
        /* Destination has exactly the inode proven complete before publication. */
        if (!sg_recovery_sync_parent(r->destination, error)) return FALSE;
        sg_recovery_discard_partial(r);
        return sg_recovery_sync_parent(r->destination, error);
    }
    if (lstat(r->destination, &info) == 0 || errno != ENOENT ||
        !identity_matches(r, r->partial_path, &info) || (guint64) info.st_size != r->bytes)
        return FALSE;
    if (link(r->partial_path, r->destination) != 0) return FALSE;
    /* If a directory sync fails, preserve the proof and report an error
     * rather than retire a possibly not-yet-durable publication. */
    if (!sg_recovery_sync_parent(r->destination, error)) return FALSE;
    sg_recovery_discard_partial(r);
    return sg_recovery_sync_parent(r->destination, error);
#endif
}
