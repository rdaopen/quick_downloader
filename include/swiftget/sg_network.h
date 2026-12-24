#ifndef SG_NETWORK_H
#define SG_NETWORK_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct SgNetwork SgNetwork;
typedef guint64 SgTransferId;

typedef enum {
    SG_NETWORK_ERROR_INVALID_ARGUMENT,
    SG_NETWORK_ERROR_INITIALIZATION,
    SG_NETWORK_ERROR_BUSY,
    SG_NETWORK_ERROR_NOT_FOUND,
    SG_NETWORK_ERROR_ENGINE
} SgNetworkError;

#define SG_NETWORK_ERROR (sg_network_error_quark())
GQuark sg_network_error_quark(void);
gboolean sg_network_strong_etag(const gchar *value);

typedef enum {
    SG_TRANSFER_SUCCESS,
    SG_TRANSFER_HTTP_ERROR,
    SG_TRANSFER_NETWORK_ERROR,
    SG_TRANSFER_SINK_ERROR,
    SG_TRANSFER_CANCELLED,
    SG_TRANSFER_ENGINE_ERROR
} SgTransferStatus;

typedef struct {
    glong http_status;
    gint64 content_length;    /* -1 when unknown */
    gboolean identity_encoding;
    gboolean has_content_range;
    const gchar *etag; /* borrowed, strong ETag only */
    const gchar *content_range; /* borrowed, NULL if absent or ambiguous */
    const gchar *effective_url; /* borrowed for callback duration */
} SgNetworkResponse;

typedef enum {
    SG_CHUNK_ACCEPT,
    SG_CHUNK_PAUSE,
    SG_CHUNK_ABORT
} SgChunkAction;

typedef struct {
    SgTransferStatus status;
    glong http_status;     /* 0 if no HTTP response was received */
    gint transport_code;   /* libcurl CURLcode as an integer */
    guint64 received_bytes; /* bytes accepted by the body callback */
    const gchar *message;  /* borrowed; valid only during completion */
    SgNetworkResponse response;
    gboolean retryable;
} SgTransferResult;

/* Borrowed chunk; consume/copy all bytes before returning TRUE.
 * FALSE aborts the transfer. A NULL callback discards the body.
 * Do not block or call mutating sg_network_* APIs from callbacks. */
typedef gboolean (*SgNetworkDataFunc)(
    SgTransferId id, const guint8 *data, gsize length, gpointer user_data);

typedef void (*SgNetworkDoneFunc)(
    SgTransferId id, const SgTransferResult *result, gpointer user_data);

/* Called once for a successful HTTP response, before any accepted body.
 * Empty bodies are validated during completion. FALSE rejects the response. */
typedef gboolean (*SgNetworkHeadersFunc)(
    SgTransferId id, const SgNetworkResponse *response, gpointer user_data);

/* ACCEPT consumes all bytes, PAUSE consumes none (curl replays the chunk),
 * ABORT fails the transfer. Never call mutating network APIs in callbacks. */
typedef SgChunkAction (*SgNetworkChunkFunc)(
    SgTransferId id, const guint8 *data, gsize length, gpointer user_data);

typedef struct {
    const gchar *url;
    glong timeout_ms;      /* 0 = no overall deadline; connect timeout still applies */
    SgNetworkDataFunc on_data;
    SgNetworkDoneFunc on_done; /* required */
    gpointer user_data;
    SgNetworkHeadersFunc on_headers; /* optional */
    SgNetworkChunkFunc on_chunk;     /* optional; mutually exclusive with on_data */
    gint64 range_start; /* 0 for full GET; positive for open-ended range */
    const gchar *if_range; /* strong ETag for range requests except a 0-0 probe */
    gboolean bounded_range; /* TRUE: inclusive range_start..range_end */
    gint64 range_end;       /* ignored for legacy full/open-ended requests */
} SgNetworkRequest;

/*
 * First call sg_core_init(). Create, control, dispatch and destroy this
 * object on one owner thread. The supplied context (or current thread-default
 * context when NULL) must be iterated only by that owner.
 * No nested main-loop iteration from callbacks.
 */
SgNetwork *sg_network_new(GMainContext *context, GError **error);

/* Stops outstanding transfers without invoking their callbacks.
 * The caller owns callback user_data and must release it after teardown. */
void sg_network_free(SgNetwork *network);

/* Copies URL/options, borrows callback user_data. Returns 0 on failure.
 * Accepted transfers deliver one completion unless network_free is called. */
SgTransferId sg_network_get(
    SgNetwork *network, const SgNetworkRequest *request, GError **error);

/* Cancellation completes synchronously on the owner thread.
 * Schedule an idle callback if cancellation is requested from a data callback. */
gboolean sg_network_cancel(
    SgNetwork *network, SgTransferId id, GError **error);

/* Resume receiving after SG_CHUNK_PAUSE, on the owner thread, outside
 * all network callbacks. The chunk callback can run before this returns. */
gboolean sg_network_unpause(
    SgNetwork *network, SgTransferId id, GError **error);

/* Owner-thread query; safe to call from a completion callback. */
guint sg_network_active_count(const SgNetwork *network);

G_END_DECLS

#endif
