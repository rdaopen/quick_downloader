
#ifndef SG_DATABASE_PRIVATE_H
#define SG_DATABASE_PRIVATE_H

#include <sqlite3.h>

#include "swiftget/sg_database.h"

struct SgDatabase {
    sqlite3 *handle;
};

gboolean sg_database_exec(
    SgDatabase *database,
    const gchar *sql,
    GError **error
);

void sg_database_set_sql_error(
    SgDatabase *database,
    GError **error
);

#endif
