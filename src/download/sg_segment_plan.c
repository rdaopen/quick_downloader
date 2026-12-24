#include "swiftget/sg_segment_plan.h"

gboolean
sg_segment_plan(gint64 total, guint count, SgSegmentRange *out)
{
    if (out == NULL || count < 2 || count > SG_SEGMENTS_MAX || total < (gint64) count)
        return FALSE;
    gint64 quotient = total / (gint64) count;
    gint64 remainder = total % (gint64) count;
    gint64 next = 0;
    for (guint i = 0; i < count; i++) {
        gint64 length = quotient + ((gint64) i < remainder ? 1 : 0);
        out[i].start = next;
        out[i].end = next + length - 1;
        next += length;
    }
    return next == total;
}

guint
sg_segment_choose_count(gint64 total, guint requested, gint64 threshold)
{
    if (requested < 2 || requested > SG_SEGMENTS_MAX || total < threshold ||
        total < 2 * SG_SEGMENT_MIN_BYTES) return 0;
    guint count = (guint) MIN((gint64) requested, total / SG_SEGMENT_MIN_BYTES);
    return count >= 2 ? count : 0;
}

guint
sg_segment_mask_count(guint mask)
{
    guint count = 0;
    for (; mask != 0; mask >>= 1) count += mask & 1U;
    return count;
}

guint64
sg_segment_mask_bytes(gint64 total, guint count, guint mask)
{
    SgSegmentRange ranges[SG_SEGMENTS_MAX];
    if (!sg_segment_plan(total, count, ranges) || mask >= (1U << count)) return 0;
    guint64 bytes = 0;
    for (guint i = 0; i < count; i++) {
        if ((mask & (1U << i)) != 0) bytes += (guint64) (ranges[i].end - ranges[i].start + 1);
    }
    return bytes;
}

static gboolean
read_number(const gchar **pos, gint64 *value)
{
    const gchar *p = *pos;
    if (*p < '0' || *p > '9') return FALSE;
    gint64 n = 0;
    do {
        gint digit = *p - '0';
        if (n > (G_MAXINT64 - digit) / 10) return FALSE;
        n = n * 10 + digit;
        p++;
    } while (*p >= '0' && *p <= '9');
    *pos = p;
    *value = n;
    return TRUE;
}

gboolean
sg_segment_parse_range(const gchar *value, SgSegmentRange *range, gint64 *total)
{
    if (value == NULL || !g_str_has_prefix(value, "bytes ") || range == NULL || total == NULL)
        return FALSE;
    const gchar *p = value + 6;
    gint64 start, end, length;
    if (!read_number(&p, &start) || *p++ != '-' ||
        !read_number(&p, &end) || *p++ != '/' ||
        !read_number(&p, &length) || *p != '\0' ||
        end < start || length <= end) return FALSE;
    range->start = start;
    range->end = end;
    *total = length;
    return TRUE;
}

gboolean
sg_segment_matches(const SgNetworkResponse *r, SgSegmentRange range,
                   gint64 total, const gchar *etag, const gchar *effective_url)
{
    SgSegmentRange actual;
    gint64 length;
    return r != NULL && r->http_status == 206 && r->identity_encoding &&
        r->has_content_range && sg_segment_parse_range(r->content_range, &actual, &length) &&
        actual.start == range.start && actual.end == range.end && length == total &&
        r->content_length == range.end - range.start + 1 &&
        sg_network_strong_etag(etag) && g_strcmp0(r->etag, etag) == 0 &&
        effective_url != NULL && *effective_url != '\0' &&
        g_strcmp0(r->effective_url, effective_url) == 0;
}
