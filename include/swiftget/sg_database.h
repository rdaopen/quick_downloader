
#ifndef SG_DATABASE_H
#define SG_DATABASE_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct SgDatabase SgDatabase;

typedef enum {
    SG_DATABASE_ERROR_OPEN,
    SG_DATABASE_ERROR_SQL,
    SG_DATABASE_ERROR_MIGRATION,
    SG_DATABASE_ERROR_IO,
    SG_DATABASE_ERROR_NOT_FOUND,
    SG_DATABASE_ERROR_INVALID_ARGUMENT
} SgDatabaseError;

#define SG_DATABASE_ERROR (sg_database_error_quark())

GQuark sg_database_error_quark(void);

SgDatabase *sg_database_open(
    const gchar *path,
    GError **error
);

SgDatabase *sg_database_open_default(
    GError **error
);

void sg_database_close(
    SgDatabase *database
);

gint sg_database_get_schema_version(
    SgDatabase *database,
    GError **error
);

G_END_DECLS

#endif
