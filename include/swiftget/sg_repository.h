
#ifndef SG_REPOSITORY_H
#define SG_REPOSITORY_H

#include "swiftget/sg_types.h"
#include "swiftget/sg_database.h"

G_BEGIN_DECLS

gint64 sg_repository_insert(
    SgDatabase *database,
    const gchar *url,
    const gchar *filename,
    const gchar *destination,
    GError **error
);

SgDownload *sg_repository_get(
    SgDatabase *database,
    gint64 id,
    GError **error
);

GPtrArray *sg_repository_list(
    SgDatabase *database,
    GError **error
);

gboolean sg_repository_update_progress(
    SgDatabase *database,
    gint64 id,
    SgDownloadStatus status,
    gint64 total_bytes,
    gint64 downloaded_bytes,
    GError **error
);

gboolean sg_repository_delete(
    SgDatabase *database,
    gint64 id,
    GError **error
);

void sg_download_free(
    SgDownload *download
);

G_END_DECLS

#endif
