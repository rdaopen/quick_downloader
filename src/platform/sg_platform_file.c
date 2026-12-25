#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#ifndef _WIN32
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
#endif

#include "swiftget/sg_platform_file.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#ifdef G_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <stdint.h>

static void
win_error(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: errno = EEXIST; break;
    case ERROR_ACCESS_DENIED: case ERROR_WRITE_PROTECT: errno = EACCES; break;
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: errno = EBUSY; break;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: errno = ENOSPC; break;
    case ERROR_INVALID_NAME: case ERROR_INVALID_PARAMETER: errno = EINVAL; break;
    default: errno = EIO; break;
    }
}

static WCHAR *
wide_path(const gchar *path)
{
    if (path == NULL) { errno = EINVAL; return NULL; }
    gunichar2 *p = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
    if (p == NULL) errno = EINVAL;
    return (WCHAR *) p;
}

static gboolean
handle_info(HANDLE h, SgFileInfo *out)
{
    BY_HANDLE_FILE_INFORMATION i;
    if (GetFileType(h) != FILE_TYPE_DISK) { errno = EINVAL; return FALSE; }
    if (!GetFileInformationByHandle(h, &i)) { win_error(GetLastError()); return FALSE; }
    if ((i.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        errno = EINVAL;
        return FALSE;
    }
    guint64 size = ((guint64) i.nFileSizeHigh << 32) | i.nFileSizeLow;
    guint64 id = ((guint64) i.nFileIndexHigh << 32) | i.nFileIndexLow;
    /* Some filesystems do not expose usable stable file IDs. Fail closed. */
    if (size > G_MAXINT64 || id == 0) { errno = EINVAL; return FALSE; }
    if (out != NULL) {
        out->device = i.dwVolumeSerialNumber;
        out->inode = id;
        out->size = (gint64) size;
    }
    return TRUE;
}

static HANDLE
open_handle(const gchar *path, DWORD access, DWORD sharing, DWORD creation)
{
    WCHAR *p = wide_path(path);
    if (p == NULL) return INVALID_HANDLE_VALUE;
    HANDLE h = CreateFileW(p, access, sharing, NULL, creation,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD err = GetLastError();
    g_free(p);
    if (h == INVALID_HANDLE_VALUE) win_error(err);
    return h;
}

static gint
to_fd(HANDLE h, gint flags)
{
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!handle_info(h, NULL)) {
        gint saved = errno; CloseHandle(h); errno = saved; return -1;
    }
    gint fd = _open_osfhandle((intptr_t) h, flags | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) { gint saved = errno; CloseHandle(h); errno = saved; }
    return fd;
}

gboolean
sg_file_info(const gchar *path, SgFileInfo *out)
{
    HANDLE h = open_handle(path, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    gboolean ok = handle_info(h, out);
    gint saved = errno;
    CloseHandle(h);
    errno = saved;
    return ok;
}

gboolean
sg_file_info_fd(gint fd, SgFileInfo *out)
{
    intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) { errno = EBADF; return FALSE; }
    return handle_info((HANDLE) raw, out);
}

gint sg_file_create_temp(gchar *path) { return g_mkstemp_full(path, _O_WRONLY | _O_BINARY | _O_NOINHERIT, 0600); }

gint
sg_file_open_write(const gchar *path)
{
    return to_fd(open_handle(path, GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ, OPEN_EXISTING), _O_WRONLY);
}

gssize sg_file_write(gint fd, const void *data, gsize length)
{
    return (gssize) _write(fd, data, (unsigned int) MIN(length, (gsize) G_MAXINT));
}

gboolean sg_file_seek(gint fd, gint64 offset)
{
    if (offset < 0) { errno = EINVAL; return FALSE; }
    return _lseeki64(fd, offset, SEEK_SET) == offset;
}

gssize sg_file_write_at(gint fd, const void *data, gsize length, gint64 offset)
{
    /* Exactly one disk writer owns this descriptor, so seek/write is safe. */
    return sg_file_seek(fd, offset) ? sg_file_write(fd, data, length) : -1;
}

gboolean sg_file_resize(gint fd, gint64 length)
{
    if (!sg_file_seek(fd, length)) return FALSE;
    intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) { errno = EBADF; return FALSE; }
    if (!SetEndOfFile((HANDLE) raw)) { win_error(GetLastError()); return FALSE; }
    return TRUE;
}

gboolean sg_file_sync(gint fd)
{
    intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) { errno = EBADF; return FALSE; }
    if (!FlushFileBuffers((HANDLE) raw)) { win_error(GetLastError()); return FALSE; }
    return TRUE;
}

gboolean sg_file_publish(const gchar *partial, const gchar *destination)
{
    WCHAR *a = wide_path(partial), *b = wide_path(destination);
    if (a == NULL || b == NULL) { g_free(a); g_free(b); return FALSE; }
    /* No REPLACE_EXISTING, no COPY_ALLOWED. Same-volume rename only. */
    gboolean ok = MoveFileExW(a, b, MOVEFILE_WRITE_THROUGH) != 0;
    DWORD err = GetLastError();
    g_free(a); g_free(b);
    if (!ok) win_error(err);
    return ok;
}

gboolean sg_file_sync_parent(const gchar *path, GError **error)
{
    /* Windows lacks a supported portable directory-fsync equivalent.
     * File data is flushed, publication uses WRITE_THROUGH. Process-crash
     * recovery is supported; sudden-power-loss metadata durability is not
     * promised. */
    (void) path; (void) error;
    return TRUE;
}

gint sg_file_lock(const gchar *path)
{
    /* No share flags: even another process's read/write open fails. */
    return to_fd(open_handle(path, GENERIC_READ | GENERIC_WRITE, 0, OPEN_ALWAYS), _O_RDWR);
}
void sg_file_unlock(gint fd) { if (fd >= 0) (void) g_close(fd, NULL); }

gchar *sg_file_resolve_database(const gchar *path)
{
    /* Resolve parent junctions/symlinks and aliases through a real handle.
     * DOS final name is normalized. Use the returned path for both SQLite
     * and its lockfile. */
    WCHAR *w = wide_path(path);
    if (w == NULL) return NULL;
    HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD e = GetLastError();
    g_free(w);
    if (h == INVALID_HANDLE_VALUE) { win_error(e); return NULL; }
    if (!handle_info(h, NULL)) { gint saved = errno; CloseHandle(h); errno = saved; return NULL; }
    DWORD needed = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0 || needed > 32768U) {
        e = GetLastError(); CloseHandle(h); win_error(e); return NULL;
    }
    WCHAR *buf = g_new(WCHAR, (gsize) needed + 1);
    DWORD got = GetFinalPathNameByHandleW(h, buf, needed + 1,
                                         FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    e = GetLastError(); CloseHandle(h);
    if (got == 0 || got > needed) { g_free(buf); win_error(e); return NULL; }
    gchar *result = g_utf16_to_utf8((gunichar2 *) buf, -1, NULL, NULL, NULL);
    g_free(buf);
    if (result == NULL) { errno = EINVAL; return NULL; }
    /* Strip the Win32 extended prefix for normal GLib/SQLite filenames.
     * Long path support remains dependent on process/OS configuration. */
    if (g_str_has_prefix(result, "\\\\?\\UNC\\")) {
        gchar *normal = g_strconcat("\\\\", result + 8, NULL);
        g_free(result); result = normal;
    } else if (g_str_has_prefix(result, "\\\\?\\")) {
        gchar *normal = g_strdup(result + 4);
        g_free(result); result = normal;
    }
    return result;
}

#else
#include <unistd.h>
#include <sys/stat.h>
#include <sys/file.h>

static gboolean
stat_info(const struct stat *s, SgFileInfo *out)
{
    if (!S_ISREG(s->st_mode) || s->st_size < 0) { errno = EINVAL; return FALSE; }
    if (out != NULL) {
        out->device = (guint64) s->st_dev;
        out->inode = (guint64) s->st_ino;
        out->size = (gint64) s->st_size;
    }
    return TRUE;
}

gboolean sg_file_info(const gchar *path, SgFileInfo *out)
{
    struct stat s;
    if (path == NULL) { errno = EINVAL; return FALSE; }
    return lstat(path, &s) == 0 && stat_info(&s, out);
}
gboolean sg_file_info_fd(gint fd, SgFileInfo *out)
{
    struct stat s;
    return fstat(fd, &s) == 0 && stat_info(&s, out);
}
gint sg_file_create_temp(gchar *path) { return g_mkstemp_full(path, O_WRONLY | O_CLOEXEC, 0600); }
gint sg_file_open_write(const gchar *path) { return g_open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600); }
gssize sg_file_write(gint fd, const void *data, gsize length) { return write(fd, data, length); }

static gboolean offset_ok(gint64 value)
{
    if (value < 0 || (gint64) (off_t) value != value) { errno = EOVERFLOW; return FALSE; }
    return TRUE;
}
gssize sg_file_write_at(gint fd, const void *data, gsize length, gint64 offset)
{
    return offset_ok(offset) ? pwrite(fd, data, length, (off_t) offset) : -1;
}
gboolean sg_file_seek(gint fd, gint64 offset)
{
    return offset_ok(offset) && lseek(fd, (off_t) offset, SEEK_SET) == (off_t) offset;
}
gboolean sg_file_resize(gint fd, gint64 length)
{
    return offset_ok(length) && ftruncate(fd, (off_t) length) == 0;
}
gboolean sg_file_sync(gint fd)
{
    gint rc;
    do { rc = fsync(fd); } while (rc != 0 && errno == EINTR);
    return rc == 0;
}
gboolean sg_file_publish(const gchar *partial, const gchar *destination)
{
    return link(partial, destination) == 0;
}
gboolean sg_file_sync_parent(const gchar *path, GError **error)
{
    gchar *dir = g_path_get_dirname(path);
    gint fd = g_open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    g_free(dir);
    gboolean ok = fd >= 0 && sg_file_sync(fd);
    gint saved = errno;
    if (fd >= 0) (void) g_close(fd, NULL);
    if (!ok) {
        g_set_error(error, G_IO_ERROR, (gint) g_io_error_from_errno(saved),
            "Cannot sync download directory: %s", g_strerror(saved));
    }
    errno = saved;
    return ok;
}
gint sg_file_lock(const gchar *path)
{
    gint fd = g_open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (fd < 0) return -1;
    if (!sg_file_info_fd(fd, NULL) || flock(fd, LOCK_EX | LOCK_NB) != 0) {
        gint saved = errno; (void) g_close(fd, NULL); errno = saved; return -1;
    }
    return fd;
}
void sg_file_unlock(gint fd)
{
    if (fd >= 0) { (void) flock(fd, LOCK_UN); (void) g_close(fd, NULL); }
}
gchar *sg_file_resolve_database(const gchar *path)
{
    char *p = realpath(path, NULL);
    if (p == NULL) return NULL;
    gchar *result = g_strdup(p);
    free(p);
    return result;
}
#endif

gboolean sg_file_valid_filename(const gchar *name)
{
    if (name == NULL || *name == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        strchr(name, '/') != NULL) return FALSE;
#ifdef G_OS_WIN32
    if (!g_utf8_validate(name, -1, NULL)) return FALSE;
    for (const gchar *p = name; *p != '\0'; p++)
        if ((guchar) *p < 32 || strchr("<>:\"\\|?*", *p) != NULL) return FALSE;
    gsize len = strlen(name);
    if (name[len-1] == ' ' || name[len-1] == '.') return FALSE;
    const gchar *dot = strchr(name, '.');
    gchar *stem = g_ascii_strup(name, dot != NULL ? (gssize) (dot - name) : -1);
    g_strchomp(stem);
    gboolean reserved = g_str_equal(stem, "CON") || g_str_equal(stem, "PRN") ||
        g_str_equal(stem, "AUX") || g_str_equal(stem, "NUL") ||
        g_str_equal(stem, "CONIN$") || g_str_equal(stem, "CONOUT$");
    if (g_str_has_prefix(stem, "COM") || g_str_has_prefix(stem, "LPT"))
        reserved = reserved || (strlen(stem) == 4 && stem[3] >= '1' && stem[3] <= '9') ||
            g_str_equal(stem + 3, "¹") || g_str_equal(stem + 3, "²") || g_str_equal(stem + 3, "³");
    g_free(stem);
    if (reserved) return FALSE;
#endif
    return TRUE;
}

gboolean sg_file_valid_destination(const gchar *path)
{
    if (path == NULL || *path == '\0') return FALSE;
#ifdef G_OS_WIN32
    /* Reject raw Win32 device/extended namespaces and alternate streams.
     * Drive-letter colon at offset 1 is the only permitted colon. */
    if (!g_utf8_validate(path, -1, NULL)) return FALSE;
    gchar *normalized = g_strdup(path);
    for (gchar *p = normalized; *p != '\0'; p++) if (*p == '/') *p = '\\';
    gboolean bad = g_str_has_prefix(normalized, "\\\\.\\") ||
        g_str_has_prefix(normalized, "\\\\?\\");
    for (gchar *p = normalized; *p != '\0'; p++)
        if (*p == ':' && (p != normalized + 1 || !g_ascii_isalpha(normalized[0]))) bad = TRUE;
    const gchar *start = normalized;
    if (g_ascii_isalpha(start[0]) && start[1] == ':') {
        if (start[2] != '\\') bad = TRUE;
        start += 2;
    }
    while (*start != '\0') {
        while (*start == '\\') start++;
        if (*start == '\0') break;
        const gchar *end = strchr(start, '\\');
        gchar *component = end != NULL ? g_strndup(start, (gsize) (end - start)) : g_strdup(start);
        /* Canonicalization handles ordinary dot components; reject reserved
         * aliases and ambiguous Win32 trailing-space/dot components. */
        if (!g_str_equal(component, ".") && !g_str_equal(component, "..") &&
            !sg_file_valid_filename(component)) bad = TRUE;
        g_free(component);
        if (end == NULL) break;
        start = end + 1;
    }
    g_free(normalized);
    if (bad) return FALSE;
#endif
    /* Reject a trailing separator or "." / ".." before canonicalization. */
    gsize n = strlen(path);
    if (G_IS_DIR_SEPARATOR(path[n-1])) return FALSE;
    gchar *base = g_path_get_basename(path);
    gboolean valid = sg_file_valid_filename(base);
    g_free(base);
    return valid;
}
