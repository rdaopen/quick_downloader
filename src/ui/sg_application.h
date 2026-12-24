#ifndef SG_APPLICATION_H
#define SG_APPLICATION_H

#include <gtk/gtk.h>
#include "swiftget/sg_manager.h"

GtkApplication *sg_application_new(SgDatabase *database, SgManager *manager,
                                    const gchar *database_path);

#endif
