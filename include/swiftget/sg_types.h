
#ifndef SG_TYPES_H
#define SG_TYPES_H

#include <glib.h>

G_BEGIN_DECLS

typedef enum {
    SG_DOWNLOAD_QUEUED      = 0,
    SG_DOWNLOAD_PREPARING   = 1,
    SG_DOWNLOAD_DOWNLOADING = 2,
    SG_DOWNLOAD_PAUSING     = 3,
    SG_DOWNLOAD_PAUSED      = 4,
    SG_DOWNLOAD_COMPLETED   = 5,
    SG_DOWNLOAD_FAILED      = 6,
    SG_DOWNLOAD_CANCELLED   = 7
} SgDownloadStatus;

typedef struct {
    gint64 id;

    gchar *url;
    gchar *filename;
    gchar *destination;

    SgDownloadStatus status;

    gint64 total_bytes;
    gint64 downloaded_bytes;

    gchar *etag;
    gchar *last_modified;
    gchar *error_message;

    gint64 created_at;
    gint64 updated_at;
} SgDownload;

G_END_DECLS

#endif
