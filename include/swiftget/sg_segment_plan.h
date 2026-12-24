#ifndef SG_SEGMENT_PLAN_H
#define SG_SEGMENT_PLAN_H
#include <glib.h>
#include "swiftget/sg_network.h"

G_BEGIN_DECLS

#define SG_SEGMENTS_MAX 8U
#define SG_SEGMENT_MIN_BYTES ((gint64) 1024 * 1024)
#define SG_SEGMENT_DEFAULT_THRESHOLD ((gint64) 8 * 1024 * 1024)

typedef struct {
    gint64 start;
    gint64 end; /* inclusive */
} SgSegmentRange;

/* Split [0,total) into count nonempty, first-to-last adjacent ranges. */
gboolean sg_segment_plan(gint64 total, guint count, SgSegmentRange *out);
guint sg_segment_choose_count(gint64 total, guint requested, gint64 threshold);
guint64 sg_segment_mask_bytes(gint64 total, guint count, guint mask);
guint sg_segment_mask_count(guint mask);
/* Strict Content-Range: bytes START-END/TOTAL, with bounded integer parsing. */
gboolean sg_segment_parse_range(const gchar *value, SgSegmentRange *range, gint64 *total);
gboolean sg_segment_matches(const SgNetworkResponse *response, SgSegmentRange range,
                             gint64 total, const gchar *etag, const gchar *effective_url);

G_END_DECLS
#endif
