#ifndef SG_PLATFORM_FILE_H
#define SG_PLATFORM_FILE_H
#include <glib.h>
G_BEGIN_DECLS

typedef struct {
    guint64 device, inode;
    gint64 size;
} SgFileInfo;

/* All paths are GLib filenames (UTF-8 on Windows). On error these functions
 * return FALSE/-1 and set errno. Only regular files are accepted; the
 * final component is not followed if it is a symlink/reparse point.
 * Parent directories are assumed trusted, as in M6/M7. */
gboolean sg_file_info(const gchar *path, SgFileInfo *out);
gboolean sg_file_info_fd(gint fd, SgFileInfo *out);
gint sg_file_create_temp(gchar *template_path);
gint sg_file_open_write(const gchar *path);
gssize sg_file_write(gint fd, const void *data, gsize length);
gssize sg_file_write_at(gint fd, const void *data, gsize length, gint64 offset);
gboolean sg_file_seek(gint fd, gint64 offset);
gboolean sg_file_resize(gint fd, gint64 length);
gboolean sg_file_sync(gint fd);
/* Same-directory publication, never overwrite. POSIX links, Windows moves.
 * Caller must close the writer first and clean up any residual partial. */
gboolean sg_file_publish(const gchar *partial, const gchar *destination);
gboolean sg_file_sync_parent(const gchar *path, GError **error);
/* Exclusive process lock with a retained lockfile. Close releases lock. */
gint sg_file_lock(const gchar *path);
void sg_file_unlock(gint fd);
gchar *sg_file_resolve_database(const gchar *path);
/* Refuse invalid output names and Windows reserved device/stream aliases.
 * Returns true on a platform where the name is a single valid component. */
gboolean sg_file_valid_filename(const gchar *filename);
gboolean sg_file_valid_destination(const gchar *path);

G_END_DECLS
#endif
