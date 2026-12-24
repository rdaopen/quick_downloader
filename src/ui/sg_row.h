#ifndef SG_ROW_H
#define SG_ROW_H

#include <glib-object.h>
#include "swiftget/sg_manager.h"

G_BEGIN_DECLS

#define SG_TYPE_ROW (sg_row_get_type())
G_DECLARE_FINAL_TYPE(SgRow, sg_row, SG, ROW, GObject)

/* Owns copies of all snapshot strings. ID is immutable after construction.
 * "changed" is emitted synchronously when updated. */
SgRow *sg_row_new(const SgManagerItem *item, gboolean managed, const gchar *filename);
void sg_row_update(SgRow *row, const SgManagerItem *item, gboolean managed);
const SgManagerItem *sg_row_item(SgRow *row);
gboolean sg_row_managed(SgRow *row);
const gchar *sg_row_filename(SgRow *row);
const gchar *sg_row_status_text(SgRow *row);
gdouble sg_row_fraction(SgRow *row);

G_END_DECLS
#endif
