#ifndef SG_NOTIFICATION_H
#define SG_NOTIFICATION_H
#include <gio/gio.h>
#include "swiftget/sg_manager.h"

/* Best-effort desktop notification, opt-in with SWIFTGET_NOTIFY=1.
 * The in-app row/status always remains the fallback. */
void sg_notification_terminal(GApplication *app, const SgManagerItem *item);
#endif
