#define G_LOG_DOMAIN "SwiftGet-Network"

#include "swiftget/sg_network.h"
#include "swiftget/sg_core.h"
#include "swiftget/sg_version.h"

#include <curl/curl.h>
#include <string.h>

#if defined(G_OS_WIN32) || defined(SG_POLLING_NETWORK)
#define SG_USE_POLLING 1
#endif

typedef struct {
    SgTransferId id;
    CURL *easy;
    SgNetworkDataFunc on_data;
    SgNetworkHeadersFunc on_headers;
    SgNetworkChunkFunc on_chunk;
    gboolean identity_encoding;
    gboolean has_content_range;
    gboolean headers_delivered;
    gchar *etag;
    gchar *content_range;
    gboolean seen_etag;
    struct curl_slist *request_headers;
    gboolean receive_paused;
    SgNetworkDoneFunc on_done;
    gpointer user_data;
    guint64 received_bytes;
    gboolean sink_error;
    gchar error_buffer[CURL_ERROR_SIZE];
} SgTransfer;

#ifndef SG_USE_POLLING
typedef struct {
    SgNetwork *network;
    curl_socket_t socket;
} SgSocketWatch;
#endif

struct SgNetwork {
    CURLM *multi;
    GMainContext *context;
    GThread *owner;
    GHashTable *sockets;   /* socket -> owned GSource */
    GHashTable *transfers; /* address of transfer id -> owned SgTransfer */
    GSource *timer;
    SgTransferId next_id;
    gboolean busy;
    gboolean failed;
    gboolean closing;
};

G_DEFINE_QUARK(sg-network-error-quark, sg_network_error)

static void drive(SgNetwork *network, curl_socket_t socket, int flags);

static void
destroy_source(gpointer data)
{
    GSource *source = data;
    g_source_destroy(source);
    g_source_unref(source);
}

static void
clear_timer(SgNetwork *network)
{
    if (network->timer != NULL) {
        GSource *source = network->timer;
        network->timer = NULL;
        destroy_source(source);
    }
}

#ifndef SG_USE_POLLING
static gboolean
on_socket_ready(GIOChannel *channel, GIOCondition condition, gpointer data)
{
    (void) channel;

    /* libcurl can replace/destroy this watch inside drive(). */
    const SgSocketWatch *watch = data;
    SgNetwork *network = watch->network;
    curl_socket_t socket = watch->socket;

    int flags = 0;
    if ((condition & G_IO_IN) != 0) {
        flags |= CURL_CSELECT_IN;
    }
    if ((condition & G_IO_OUT) != 0) {
        flags |= CURL_CSELECT_OUT;
    }
    if ((condition & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) != 0) {
        flags |= CURL_CSELECT_ERR;
    }

    drive(network, socket, flags);
    return G_SOURCE_CONTINUE;
}

static int
on_curl_socket(CURL *easy, curl_socket_t socket, int what,
               void *client_data, void *socket_data)
{
    (void) easy;
    (void) socket_data;

    SgNetwork *network = client_data;
    gpointer key = GSIZE_TO_POINTER((gsize) socket);

    /* Remove previous source before changing interest. The map, not curl,
     * owns the source. No curl_multi_assign() is necessary. */
    g_hash_table_remove(network->sockets, key);

    if (what == CURL_POLL_REMOVE || what == CURL_POLL_NONE ||
        network->closing || network->failed) {
        return 0;
    }

    GIOCondition condition = G_IO_ERR | G_IO_HUP | G_IO_NVAL;
    switch (what) {
    case CURL_POLL_IN:
        condition |= G_IO_IN;
        break;
    case CURL_POLL_OUT:
        condition |= G_IO_OUT;
        break;
    case CURL_POLL_INOUT:
        condition |= G_IO_IN | G_IO_OUT;
        break;
    default:
        return -1;
    }

    GIOChannel *channel = g_io_channel_unix_new(socket);
    if (channel == NULL) {
        return -1;
    }

    /* libcurl, not GLib, owns and closes the socket. */
    g_io_channel_set_close_on_unref(channel, FALSE);
    GSource *source = g_io_create_watch(channel, condition);
    g_io_channel_unref(channel);
    if (source == NULL) {
        return -1;
    }

    SgSocketWatch *watch = g_new(SgSocketWatch, 1);
    watch->network = network;
    watch->socket = socket;
    g_source_set_callback(source, G_SOURCE_FUNC(on_socket_ready),
                          watch, g_free);
    if (g_source_attach(source, network->context) == 0) {
        destroy_source(source);
        return -1;
    }

    g_hash_table_insert(network->sockets, key, source);
    return 0;
}

static gboolean
on_timeout(gpointer data)
{
    SgNetwork *network = data;

    /* Release our reference before driving curl: it can install a new timer. */
    GSource *fired = network->timer;
    network->timer = NULL;
    if (fired != NULL) {
        g_source_unref(fired);
    }

    drive(network, CURL_SOCKET_TIMEOUT, 0);
    return G_SOURCE_REMOVE;
}

static int
on_curl_timer(CURLM *multi, long timeout_ms, void *client_data)
{
    (void) multi;

    SgNetwork *network = client_data;
    clear_timer(network);

    if (timeout_ms < 0 || network->closing || network->failed) {
        return 0;
    }

    guint interval = (guint64) timeout_ms > G_MAXUINT
        ? G_MAXUINT : (guint) timeout_ms;

    /* Even a zero timeout gets a source; never recursively call curl from
     * its own timer callback. */
    /* Avoid a constantly ready zero timer starving other GLib work. */
    network->timer = g_timeout_source_new(MAX(interval, 1U));
    g_source_set_callback(network->timer, on_timeout, network, NULL);
    if (g_source_attach(network->timer, network->context) == 0) {
        clear_timer(network);
        return -1;
    }
    return 0;
}
#else
/* Win32 SOCKET is pointer-sized, while GLib's historic GIOChannel socket
 * constructor accepts gint. Avoid the narrowing and socket-watch ownership
 * mismatch entirely. curl_multi_perform is driven by a single active-only
 * timer; it does not wait for network readiness on the GTK main thread. */
static gboolean
poll_tick(gpointer data)
{
    SgNetwork *network = data;
    drive(network, CURL_SOCKET_TIMEOUT, 0);
    if (network->closing || network->failed ||
        g_hash_table_size(network->transfers) == 0) {
        GSource *fired = network->timer;
        network->timer = NULL;
        if (fired != NULL) g_source_unref(fired);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static int
on_curl_timer(CURLM *multi, long timeout_ms, void *client_data)
{
    (void) multi; (void) timeout_ms;
    SgNetwork *network = client_data;
    if (network->timer != NULL || network->closing || network->failed) return 0;
    network->timer = g_timeout_source_new(10);
    g_source_set_callback(network->timer, poll_tick, network, NULL);
    if (g_source_attach(network->timer, network->context) == 0) {
        clear_timer(network);
        return -1;
    }
    return 0;
}
#endif

gboolean
sg_network_strong_etag(const gchar *value)
{
    if (value == NULL) {
        return FALSE;
    }
    gsize n = strlen(value);
    if (n < 2 || value[0] != '"' || value[n - 1] != '"') {
        return FALSE;
    }
    for (gsize i = 1; i + 1 < n; i++) {
        guchar c = (guchar) value[i];
        if (c < 0x21 || c == 0x22 || c > 0x7e) {
            return FALSE;
        }
    }
    return TRUE;
}

static SgNetworkResponse
response_info(SgTransfer *transfer)
{
    long status = 0;
    curl_off_t length = -1;
    (void) curl_easy_getinfo(transfer->easy, CURLINFO_RESPONSE_CODE, &status);
    (void) curl_easy_getinfo(transfer->easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,
                            &length);
    char *effective = NULL;
    (void) curl_easy_getinfo(transfer->easy, CURLINFO_EFFECTIVE_URL, &effective);
    SgNetworkResponse info = {
        .http_status = status,
        .content_length = length < 0 || (guint64) length > G_MAXINT64
            ? -1 : (gint64) length,
        .identity_encoding = transfer->identity_encoding,
        .has_content_range = transfer->has_content_range,
        .etag = transfer->etag,
        .content_range = transfer->content_range,
        .effective_url = effective
    };
    return info;
}

static gsize
on_header(char *data, gsize size, gsize count, void *user_data)
{
    SgTransfer *transfer = user_data;
    if (size != 0 && count > G_MAXSIZE / size) {
        return 0;
    }
    gsize length = size * count;
    /* New HTTP response block (including redirects or 1xx). */
    if (length >= 5 && g_ascii_strncasecmp(data, "HTTP/", 5) == 0) {
        transfer->identity_encoding = TRUE;
        transfer->has_content_range = FALSE;
        transfer->headers_delivered = FALSE;
        transfer->seen_etag = FALSE;
        g_clear_pointer(&transfer->etag, g_free);
        g_clear_pointer(&transfer->content_range, g_free);
    } else if (length >= 17 &&
               g_ascii_strncasecmp(data, "Content-Encoding:", 17) == 0) {
        gchar *value = g_strndup(data + 17, length - 17);
        g_strstrip(value);
        if (g_ascii_strcasecmp(value, "identity") != 0) {
            transfer->identity_encoding = FALSE;
        }
        g_free(value);
    } else if (length >= 14 &&
               g_ascii_strncasecmp(data, "Content-Range:", 14) == 0) {
        if (!transfer->has_content_range) {
            transfer->content_range = g_strndup(data + 14, length - 14);
            g_strstrip(transfer->content_range);
        } else {
            g_clear_pointer(&transfer->content_range, g_free);
        }
        transfer->has_content_range = TRUE;
    } else if (length >= 5 && g_ascii_strncasecmp(data, "ETag:", 5) == 0) {
        if (!transfer->seen_etag) {
            gchar *value = g_strndup(data + 5, length - 5);
            g_strstrip(value);
            if (sg_network_strong_etag(value)) {
                transfer->etag = value;
            } else {
                g_free(value);
            }
        } else {
            g_clear_pointer(&transfer->etag, g_free);
        }
        transfer->seen_etag = TRUE;
    }
    return length;
}

static gboolean
deliver_headers(SgTransfer *transfer)
{
    if (!transfer->headers_delivered) {
        transfer->headers_delivered = TRUE;
        SgNetworkResponse info = response_info(transfer);
        if (transfer->on_headers != NULL &&
            !transfer->on_headers(transfer->id, &info, transfer->user_data)) {
            transfer->sink_error = TRUE;
            return FALSE;
        }
    }
    return !transfer->sink_error;
}

static gsize
on_body(char *data, gsize size, gsize count, void *user_data)
{
    SgTransfer *transfer = user_data;
    if (size != 0 && count > G_MAXSIZE / size) {
        transfer->sink_error = TRUE;
        return 0;
    }
    gsize length = size * count;
    long status = 0;
    if (curl_easy_getinfo(transfer->easy, CURLINFO_RESPONSE_CODE, &status)
        != CURLE_OK || status < 200 || status >= 300) {
        return length;
    }

    if (!deliver_headers(transfer) ||
        (guint64) length > G_MAXUINT64 - transfer->received_bytes) {
        transfer->sink_error = TRUE;
        return 0;
    }
    if (length == 0) {
        return 0;
    }
    if (transfer->on_chunk != NULL) {
        SgChunkAction action = transfer->on_chunk(
            transfer->id, (const guint8 *) data, length, transfer->user_data);
        if (action == SG_CHUNK_PAUSE) {
            transfer->receive_paused = TRUE;
            return CURL_WRITEFUNC_PAUSE;
        }
        if (action != SG_CHUNK_ACCEPT) {
            transfer->sink_error = TRUE;
            return 0;
        }
    } else if (transfer->on_data != NULL &&
               !transfer->on_data(transfer->id, (const guint8 *) data,
                                  length, transfer->user_data)) {
        transfer->sink_error = TRUE;
        return 0;
    }
    transfer->received_bytes += (guint64) length;
    return length;
}

static void
transfer_free(SgTransfer *transfer)
{
    if (transfer->easy != NULL) {
        curl_easy_cleanup(transfer->easy);
    }
    curl_slist_free_all(transfer->request_headers);
    g_free(transfer->etag);
    g_free(transfer->content_range);
    g_free(transfer);
}

static gboolean
is_retryable(SgTransferStatus status, CURLcode code, long http)
{
    if (status == SG_TRANSFER_HTTP_ERROR) {
        return http == 408 || http == 500 || http == 502 ||
            http == 503 || http == 504;
    }
    if (status != SG_TRANSFER_NETWORK_ERROR) {
        return FALSE;
    }
    switch (code) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_PARTIAL_FILE:
        return TRUE;
    default:
        return FALSE;
    }
}

static void
report_transfer(SgTransfer *transfer, SgTransferStatus status,
                CURLcode code, const gchar *override_message)
{
    long http_status = 0;
    (void) curl_easy_getinfo(transfer->easy, CURLINFO_RESPONSE_CODE,
                            &http_status);

    const gchar *message = override_message;
    if (message == NULL) {
        message = transfer->error_buffer[0] != '\0'
            ? transfer->error_buffer : curl_easy_strerror(code);
    }

    SgTransferResult result = {
        .status = status,
        .http_status = http_status,
        .transport_code = (gint) code,
        .received_bytes = transfer->received_bytes,
        .message = message,
        .response = response_info(transfer),
        .retryable = is_retryable(status, code, http_status)
    };

    transfer->on_done(transfer->id, &result, transfer->user_data);
    transfer_free(transfer);
}

static void
fail_engine(SgNetwork *network, const gchar *message)
{
    /* Called only outside libcurl callbacks, with busy == TRUE.
     * Stop all sources before tearing down the multi handle. */
    network->failed = TRUE;
    clear_timer(network);
    g_hash_table_remove_all(network->sockets);

    GList *pending = g_hash_table_get_values(network->transfers);
    for (GList *item = pending; item != NULL; item = item->next) {
        SgTransfer *transfer = item->data;
        CURLMcode code = curl_multi_remove_handle(network->multi,
                                                  transfer->easy);
        if (code != CURLM_OK) {
            g_warning("Failed to detach transfer: %s",
                      curl_multi_strerror(code));
        }
    }
    curl_multi_cleanup(network->multi);
    network->multi = NULL;
    g_hash_table_remove_all(network->transfers);

    for (GList *item = pending; item != NULL; item = item->next) {
        report_transfer(item->data, SG_TRANSFER_ENGINE_ERROR,
                        CURLE_FAILED_INIT, message);
    }
    g_list_free(pending);
}

static gboolean
detach_transfer(SgNetwork *network, SgTransfer *transfer)
{
    CURLMcode code = curl_multi_remove_handle(network->multi, transfer->easy);
    if (code != CURLM_OK) {
        fail_engine(network, curl_multi_strerror(code));
        return FALSE;
    }
    g_hash_table_remove(network->transfers, &transfer->id);
    return TRUE;
}

static void
collect_completed(SgNetwork *network)
{
    int remaining = 0;
    CURLMsg *message;

    while ((message = curl_multi_info_read(network->multi, &remaining))
           != NULL) {
        if (message->msg != CURLMSG_DONE) {
            continue;
        }

        /* Copy message fields before removing the easy handle. */
        CURL *easy = message->easy_handle;
        CURLcode code = message->data.result;
        char *private_data = NULL;
        if (curl_easy_getinfo(easy, CURLINFO_PRIVATE, &private_data)
            != CURLE_OK || private_data == NULL) {
            fail_engine(network, "Missing transfer context");
            return;
        }
        SgTransfer *transfer = (SgTransfer *) private_data;

        long http_status = 0;
        (void) curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &http_status);

        /* Validate successful zero-byte responses too. */
        if (code == CURLE_OK && http_status >= 200 && http_status < 300) {
            (void) deliver_headers(transfer);
        }
        SgTransferStatus status;
        const gchar *description = NULL;
        if (transfer->sink_error) {
            status = SG_TRANSFER_SINK_ERROR;
            description = "Response body rejected by sink";
        } else if (code == CURLE_HTTP_RETURNED_ERROR ||
                   (code == CURLE_OK &&
                    (http_status < 200 || http_status >= 300))) {
            status = SG_TRANSFER_HTTP_ERROR;
            description = "HTTP response was not successful";
        } else if (code != CURLE_OK) {
            status = SG_TRANSFER_NETWORK_ERROR;
        } else {
            status = SG_TRANSFER_SUCCESS;
            description = "Transfer completed";
        }

        if (!detach_transfer(network, transfer)) {
            return;
        }
        report_transfer(transfer, status, code, description);
    }
}

static void
drive(SgNetwork *network, curl_socket_t socket, int flags)
{
    if (network->closing || network->failed || network->busy) {
        return;
    }

    /* Owner-thread contract: no nested context iteration in callbacks. */
    g_return_if_fail(network->owner == g_thread_self());

    network->busy = TRUE;
    int running = 0;
#ifdef SG_USE_POLLING
    (void) socket; (void) flags;
    CURLMcode code = curl_multi_perform(network->multi, &running);
#else
    CURLMcode code = curl_multi_socket_action(network->multi, socket,
                                             flags, &running);
#endif
    if (code != CURLM_OK) {
        fail_engine(network, curl_multi_strerror(code));
    } else {
        collect_completed(network);
    }
    network->busy = FALSE;
}

static gboolean
can_mutate(SgNetwork *network, GError **error)
{
    if (network == NULL || network->owner != g_thread_self()) {
        g_set_error_literal(error, SG_NETWORK_ERROR,
                            SG_NETWORK_ERROR_INVALID_ARGUMENT,
                            "Network must be controlled by its owner thread");
        return FALSE;
    }
    if (network->busy || network->closing) {
        g_set_error_literal(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_BUSY,
                            "Networking cannot be changed during callbacks");
        return FALSE;
    }
    if (network->failed) {
        g_set_error_literal(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_ENGINE,
                            "Network engine has failed; recreate it");
        return FALSE;
    }
    return TRUE;
}

SgNetwork *
sg_network_new(GMainContext *context, GError **error)
{
    if (!sg_core_is_initialized()) {
        g_set_error_literal(error, SG_NETWORK_ERROR,
                            SG_NETWORK_ERROR_INITIALIZATION,
                            "Initialize SwiftGet core first");
        return NULL;
    }

    const curl_version_info_data *version = curl_version_info(CURLVERSION_NOW);
    if (version != NULL && (version->features & CURL_VERSION_ASYNCHDNS) == 0) {
        g_message("libcurl has no asynchronous DNS resolver; hostname lookup may block");
    }

    SgNetwork *network = g_new0(SgNetwork, 1);
    network->owner = g_thread_ref(g_thread_self());
    network->context = context != NULL
        ? g_main_context_ref(context) : g_main_context_ref_thread_default();
    network->sockets = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                             NULL, destroy_source);
    network->transfers = g_hash_table_new(g_int64_hash, g_int64_equal);
    network->multi = curl_multi_init();
    if (network->multi == NULL) {
        g_set_error_literal(error, SG_NETWORK_ERROR,
                            SG_NETWORK_ERROR_INITIALIZATION,
                            "Cannot initialize libcurl Multi");
        sg_network_free(network);
        return NULL;
    }

    CURLMcode code;
#define SG_MULTI_OPTION(option, value) \
    do { \
        code = curl_multi_setopt(network->multi, option, value); \
        if (code != CURLM_OK) { goto setup_failed; } \
    } while (0)

#ifndef SG_USE_POLLING
    SG_MULTI_OPTION(CURLMOPT_SOCKETFUNCTION, on_curl_socket);
    SG_MULTI_OPTION(CURLMOPT_SOCKETDATA, network);
    SG_MULTI_OPTION(CURLMOPT_TIMERFUNCTION, on_curl_timer);
    SG_MULTI_OPTION(CURLMOPT_TIMERDATA, network);
#endif
    SG_MULTI_OPTION(CURLMOPT_MAX_TOTAL_CONNECTIONS, 16L);
    SG_MULTI_OPTION(CURLMOPT_MAX_HOST_CONNECTIONS, 6L);
#undef SG_MULTI_OPTION

    return network;

setup_failed:
    g_set_error(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_INITIALIZATION,
                "Cannot configure libcurl Multi: %s",
                curl_multi_strerror(code));
    sg_network_free(network);
    return NULL;
}

void
sg_network_free(SgNetwork *network)
{
    if (network == NULL) {
        return;
    }
    g_return_if_fail(network->owner == g_thread_self());
    g_return_if_fail(!network->busy);

    network->closing = TRUE;
    clear_timer(network);
    g_hash_table_remove_all(network->sockets);

    GList *pending = g_hash_table_get_values(network->transfers);
    if (network->multi != NULL) {
        for (GList *item = pending; item != NULL; item = item->next) {
            SgTransfer *transfer = item->data;
            CURLMcode code = curl_multi_remove_handle(network->multi,
                                                      transfer->easy);
            if (code != CURLM_OK) {
                g_warning("Failed to detach transfer: %s",
                          curl_multi_strerror(code));
            }
        }
        curl_multi_cleanup(network->multi);
    }

    g_hash_table_remove_all(network->transfers);
    for (GList *item = pending; item != NULL; item = item->next) {
        transfer_free(item->data);
    }
    g_list_free(pending);
    g_hash_table_unref(network->transfers);
    g_hash_table_unref(network->sockets);
    g_main_context_unref(network->context);
    g_thread_unref(network->owner);
    g_free(network);
}

static gboolean
validate_url(const gchar *url, GError **error)
{
    if (url == NULL || *url == '\0') {
        goto invalid;
    }
    GUri *uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
    if (uri == NULL) {
        goto invalid;
    }
    const gchar *scheme = g_uri_get_scheme(uri);
    const gchar *host = g_uri_get_host(uri);
    gboolean allowed = scheme != NULL && host != NULL && *host != '\0' &&
        (g_ascii_strcasecmp(scheme, "http") == 0 ||
         g_ascii_strcasecmp(scheme, "https") == 0) &&
        g_uri_get_userinfo(uri) == NULL;
    g_uri_unref(uri);
    if (allowed) {
        return TRUE;
    }

invalid:
    g_set_error_literal(error, SG_NETWORK_ERROR,
                        SG_NETWORK_ERROR_INVALID_ARGUMENT,
                        "An HTTP(S) URL with a host and no userinfo is required");
    return FALSE;
}

SgTransferId
sg_network_get(SgNetwork *network, const SgNetworkRequest *request,
               GError **error)
{
    if (!can_mutate(network, error)) {
        return 0;
    }
    if (request == NULL || request->on_done == NULL ||
        request->timeout_ms < 0 || request->range_start < 0 ||
        (request->bounded_range && request->range_end < request->range_start) ||
        ((request->range_start > 0 || request->bounded_range) &&
         !(request->bounded_range && request->range_start == 0 &&
           request->range_end == 0 && request->if_range == NULL) &&
         !sg_network_strong_etag(request->if_range)) ||
        (request->on_data != NULL && request->on_chunk != NULL)) {
        g_set_error_literal(error, SG_NETWORK_ERROR,
                            SG_NETWORK_ERROR_INVALID_ARGUMENT,
                            "Request, completion callback and valid timeout required");
        return 0;
    }
    if (!validate_url(request->url, error)) {
        return 0;
    }
    if (network->next_id == G_MAXUINT64) {
        g_set_error_literal(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_ENGINE,
                            "Transfer IDs exhausted");
        return 0;
    }

    SgTransfer *transfer = g_new0(SgTransfer, 1);
    transfer->id = ++network->next_id;
    transfer->on_data = request->on_data;
    transfer->on_headers = request->on_headers;
    transfer->on_chunk = request->on_chunk;
    transfer->identity_encoding = TRUE;
    transfer->on_done = request->on_done;
    transfer->user_data = request->user_data;
    transfer->easy = curl_easy_init();
    if (transfer->easy == NULL) {
        g_set_error_literal(error, SG_NETWORK_ERROR,
                            SG_NETWORK_ERROR_INITIALIZATION,
                            "Cannot initialize HTTP transfer");
        transfer_free(transfer);
        return 0;
    }

    CURLcode code;
#define SG_EASY_OPTION(option, value) \
    do { \
        code = curl_easy_setopt(transfer->easy, option, value); \
        if (code != CURLE_OK) { goto option_failed; } \
    } while (0)

    SG_EASY_OPTION(CURLOPT_URL, request->url);
    SG_EASY_OPTION(CURLOPT_HTTPGET, 1L);
    if (request->range_start > 0 || request->bounded_range) {
        gchar *range = request->bounded_range
            ? g_strdup_printf("%" G_GINT64_FORMAT "-%" G_GINT64_FORMAT,
                request->range_start, request->range_end)
            : g_strdup_printf("%" G_GINT64_FORMAT "-", request->range_start);
        code = curl_easy_setopt(transfer->easy, CURLOPT_RANGE, range);
        g_free(range);
        if (code != CURLE_OK) {
            goto option_failed;
        }
        if (request->if_range != NULL) {
            gchar *header = g_strconcat("If-Range: ", request->if_range, NULL);
            transfer->request_headers = curl_slist_append(NULL, header);
            g_free(header);
            if (transfer->request_headers == NULL) {
                code = CURLE_OUT_OF_MEMORY;
                goto option_failed;
            }
            SG_EASY_OPTION(CURLOPT_HTTPHEADER, transfer->request_headers);
        }
    }
    SG_EASY_OPTION(CURLOPT_PRIVATE, transfer);
    SG_EASY_OPTION(CURLOPT_ERRORBUFFER, transfer->error_buffer);
    SG_EASY_OPTION(CURLOPT_WRITEFUNCTION, on_body);
    SG_EASY_OPTION(CURLOPT_WRITEDATA, transfer);
    SG_EASY_OPTION(CURLOPT_HEADERFUNCTION, on_header);
    SG_EASY_OPTION(CURLOPT_HEADERDATA, transfer);
    SG_EASY_OPTION(CURLOPT_NOSIGNAL, 1L);
    SG_EASY_OPTION(CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    SG_EASY_OPTION(CURLOPT_TIMEOUT_MS, request->timeout_ms);
    SG_EASY_OPTION(CURLOPT_FOLLOWLOCATION, (request->range_start > 0 || request->bounded_range) ? 0L : 1L);
    SG_EASY_OPTION(CURLOPT_MAXREDIRS, 5L);
    SG_EASY_OPTION(CURLOPT_FAILONERROR, 1L);
    SG_EASY_OPTION(CURLOPT_SSL_VERIFYPEER, 1L);
    SG_EASY_OPTION(CURLOPT_SSL_VERIFYHOST, 2L);
    SG_EASY_OPTION(CURLOPT_USERAGENT, "SwiftGet/" SG_VERSION_STRING);
    SG_EASY_OPTION(CURLOPT_ACCEPT_ENCODING, "identity");
    SG_EASY_OPTION(CURLOPT_HTTP_CONTENT_DECODING, 0L);
    if (request->on_chunk != NULL) {
        SG_EASY_OPTION(CURLOPT_HTTP_VERSION, (long) CURL_HTTP_VERSION_1_1);
    }

#if LIBCURL_VERSION_NUM >= 0x075500
    SG_EASY_OPTION(CURLOPT_PROTOCOLS_STR, "http,https");
    SG_EASY_OPTION(CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    SG_EASY_OPTION(CURLOPT_PROTOCOLS, (long) (CURLPROTO_HTTP | CURLPROTO_HTTPS));
    SG_EASY_OPTION(CURLOPT_REDIR_PROTOCOLS, (long) (CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
#undef SG_EASY_OPTION

    CURLMcode multi_code = curl_multi_add_handle(network->multi, transfer->easy);
    if (multi_code != CURLM_OK) {
        g_set_error(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_ENGINE,
                    "Cannot register transfer: %s",
                    curl_multi_strerror(multi_code));
        transfer_free(transfer);
        return 0;
    }

    /* Socket mode schedules a timer via curl; polling mode arms its own. */
#ifdef SG_USE_POLLING
    if (on_curl_timer(network->multi, 0, network) != 0) {
        (void) curl_multi_remove_handle(network->multi, transfer->easy);
        transfer_free(transfer);
        g_set_error_literal(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_ENGINE,
                            "Cannot schedule polling source");
        return 0;
    }
#endif
    g_hash_table_insert(network->transfers, &transfer->id, transfer);
    return transfer->id;

option_failed:
    g_set_error(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_INITIALIZATION,
                "Cannot configure transfer: %s", curl_easy_strerror(code));
    transfer_free(transfer);
    return 0;
}

gboolean
sg_network_cancel(SgNetwork *network, SgTransferId id, GError **error)
{
    if (!can_mutate(network, error)) {
        return FALSE;
    }
    SgTransfer *transfer = g_hash_table_lookup(network->transfers, &id);
    if (transfer == NULL) {
        g_set_error_literal(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_NOT_FOUND,
                            "Transfer is not active");
        return FALSE;
    }

    network->busy = TRUE;
    if (!detach_transfer(network, transfer)) {
        network->busy = FALSE;
        g_set_error_literal(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_ENGINE,
                            "Engine failed while cancelling transfer");
        return FALSE;
    }

    report_transfer(transfer, SG_TRANSFER_CANCELLED,
                    CURLE_ABORTED_BY_CALLBACK, "Transfer cancelled");
    network->busy = FALSE;
    return TRUE;
}

gboolean
sg_network_unpause(SgNetwork *network, SgTransferId id, GError **error)
{
    if (!can_mutate(network, error)) {
        return FALSE;
    }
    SgTransfer *transfer = g_hash_table_lookup(network->transfers, &id);
    if (transfer == NULL || !transfer->receive_paused) {
        g_set_error_literal(error, SG_NETWORK_ERROR,
                            SG_NETWORK_ERROR_INVALID_ARGUMENT,
                            "Transfer is not paused");
        return FALSE;
    }

    network->busy = TRUE;
    transfer->receive_paused = FALSE;
    CURLcode code = curl_easy_pause(transfer->easy, CURLPAUSE_CONT);
    if (code != CURLE_OK) {
        if (detach_transfer(network, transfer)) {
            report_transfer(transfer,
                            transfer->sink_error ? SG_TRANSFER_SINK_ERROR
                                                 : SG_TRANSFER_NETWORK_ERROR,
                            code, NULL);
        }
        network->busy = FALSE;
        g_set_error(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_ENGINE,
                    "Cannot resume receiving: %s", curl_easy_strerror(code));
        return FALSE;
    }
    network->busy = FALSE;
    /* Schedule a nonrecursive kick, even if curl's timer did not change. */
    if (on_curl_timer(network->multi, 0, network) != 0) {
        network->busy = TRUE;
        fail_engine(network, "Cannot schedule receive resumption");
        network->busy = FALSE;
        g_set_error_literal(error, SG_NETWORK_ERROR, SG_NETWORK_ERROR_ENGINE,
                            "Cannot schedule receive resumption");
        return FALSE;
    }
    return TRUE;
}

guint
sg_network_active_count(const SgNetwork *network)
{
    g_return_val_if_fail(network != NULL, 0);
    g_return_val_if_fail(network->owner == g_thread_self(), 0);
    return g_hash_table_size(network->transfers);
}
