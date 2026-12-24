#ifndef SG_DASHBOARD_H
#define SG_DASHBOARD_H

#include <gtk/gtk.h>
#include "swiftget/sg_manager.h"

typedef struct SgDashboard SgDashboard;

/* All methods on GTK's main context. Database and manager are borrowed;
 * stop/free the dashboard before closing them. */
SgDashboard *sg_dashboard_new(GtkApplication *app, SgDatabase *database,
                              SgManager *manager, const gchar *database_path);
void sg_dashboard_present(SgDashboard *dashboard);
gboolean sg_dashboard_is_closed(SgDashboard *dashboard);
void sg_dashboard_free(SgDashboard *dashboard);

#endif
