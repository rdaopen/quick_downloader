#ifndef SG_CORE_H
#define SG_CORE_H

#include <glib.h>

G_BEGIN_DECLS

gboolean sg_core_init(void);

void sg_core_shutdown(void);

gboolean sg_core_is_initialized(void);

const gchar *sg_core_get_version(void);

G_END_DECLS

#endif
