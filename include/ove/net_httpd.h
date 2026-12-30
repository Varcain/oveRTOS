/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_NET_HTTPD_H
#define OVE_NET_HTTPD_H

/**
 * @file net_httpd.h
 * @defgroup ove_net_httpd HTTP Server
 * @brief Lightweight embedded HTTP server with REST API routing.
 *
 * Provides a single-threaded HTTP/1.1 server with path-based route
 * registration, JSON response helpers, and an optional built-in
 * web dashboard for device management.
 *
 * @note Requires @c CONFIG_OVE_NET_HTTPD (implies @c CONFIG_OVE_NET).
 * @{
 */

#include "ove/types.h"
#include "ove/net.h"
#include "ove_config.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_OVE_NET_HTTPD

/** Native string/output capacities, in bytes including terminators. */
#define OVE_HTTPD_METHOD_SIZE 8
#define OVE_HTTPD_ROUTE_SIZE 64
#define OVE_HTTPD_HEADER_SIZE 256
#define OVE_HTTPD_ERROR_ESCAPED_SIZE 192

/** @brief Maximum number of registered routes. */
#define OVE_HTTPD_MAX_ROUTES 16

/** @brief Maximum path segments for parsing (e.g. /api/leds/0 = 3). */
#define OVE_HTTPD_MAX_SEGMENTS 8

/** @brief Opaque HTTP request. */
typedef struct ove_httpd_req ove_httpd_req_t;

/** @brief Opaque HTTP response. */
typedef struct ove_httpd_resp ove_httpd_resp_t;

/**
 * @brief Route handler callback.
 *
 * Runs on the server's single @c httpd thread (8 KiB stack, OVE_PRIO_NORMAL),
 * one request at a time, so a slow handler delays every client.  Must not
 * call ove_httpd_stop(), which waits for that thread.
 *
 * @return OVE_OK on success (response sent), negative error code on failure.
 */
typedef int (*ove_httpd_handler_t)(ove_httpd_req_t *req, ove_httpd_resp_t *resp);

/**
 * @brief HTTP server configuration.
 */
typedef struct {
	uint16_t port;	   /**< Listen port (default 80). */
	int max_body_size; /**< Max POST body bytes (default 1024). */
} ove_httpd_config_t;

/**
 * @brief Start the HTTP server.
 *
 * Spawns a background task that accepts connections on the configured port.
 * Routes may be registered before or after starting, from any thread; a
 * route added while the server runs serves the requests after it.
 *
 * @param[in] cfg Server configuration (NULL for defaults).
 * @return OVE_OK on success, @c OVE_ERR_BUSY if already running, or another
 *         negative error code on failure.
 */
OVE_NODISCARD int ove_httpd_start(const ove_httpd_config_t *cfg);

/**
 * @brief Stop the HTTP server and close the listening socket.
 *
 * Waits for the server thread to exit, so no handler is running once this
 * returns; never call it from a handler.  On its way out the server thread
 * sends each open WebSocket connection a close frame (1001, going away),
 * calls its @c on_close and closes it.
 */
void ove_httpd_stop(void);

/**
 * @brief Register a route handler.
 *
 * Copies method (at most 7 bytes) and path (at most 63 bytes). Longer
 * identifiers fail before claiming a slot; only @p handler is retained.
 *
 * @param[in] method  HTTP method ("GET" or "POST").
 * @param[in] path    URL path prefix (e.g. "/api/leds").
 * @param[in] handler Callback function.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM if an argument is NULL,
 *         OVE_ERR_NAME_TOO_LONG if an identifier exceeds its field, or
 *         OVE_ERR_NO_MEMORY if the route table is full.
 */
OVE_NODISCARD int ove_httpd_route(const char *method, const char *path,
				  ove_httpd_handler_t handler);

/**
 * @brief Register built-in dashboard routes (/api/info, /api/leds, etc.).
 *
 * Adds the standard device management API, before or after
 * ove_httpd_start().
 */
void ove_httpd_register_builtin_routes(void);

/**
 * @brief Override the interface queried by /api/info and /api/network.
 *
 * Each request reads the backend default unless a handle is selected.
 * Unavailable addresses appear as 0.0.0.0. The listening socket is unchanged.
 *
 * Change selection only while stopped and serialize with start and stop.
 * Stop retains the handle. Keep it valid at a stable address and reserve
 * it for the server until you clear the selection.
 *
 * @param[in] netif Borrowed interface handle or NULL to restore the default.
 */
void ove_httpd_set_netif(ove_netif_t netif);

/* ── Optional module hooks ──────────────────────────────────── */

#ifdef CONFIG_OVE_AUDIO
struct ove_audio_graph;
/** @brief Set the audio graph for /api/audio/stats. */
void ove_httpd_set_audio_graph(struct ove_audio_graph *g);
#endif

#ifdef CONFIG_OVE_INFER
/** @brief Set the ML model for /api/infer/stats. */
void ove_httpd_set_model(ove_model_t model);
#endif

/* ── Request accessors ───────────────────────────────────────── */

/** @brief Get the HTTP method string ("GET" or "POST"). */
const char *ove_httpd_req_method(ove_httpd_req_t *req);

/** @brief Get the full request path (e.g. "/api/leds/0"). */
const char *ove_httpd_req_path(ove_httpd_req_t *req);

/** @brief Get the query string after '?' (or NULL). */
const char *ove_httpd_req_query(ove_httpd_req_t *req);

/** @brief Get the request body (or NULL). */
const char *ove_httpd_req_body(ove_httpd_req_t *req);

/** @brief Get the request body length. */
size_t ove_httpd_req_body_len(ove_httpd_req_t *req);

/**
 * @brief Get a path segment by index.
 *
 * For path "/api/leds/0": segment 0="api", 1="leds", 2="0".
 *
 * @param[in] req Request.
 * @param[in] idx Segment index (0-based).
 * @return Segment string or NULL if out of range.
 */
const char *ove_httpd_req_segment(ove_httpd_req_t *req, int idx);

/* ── Response helpers ────────────────────────────────────────── */

/** @brief Send a NUL-terminated JSON response.
 * Response helpers prepare the complete header/body metadata before I/O.
 * Preparation errors leave the response unsent and permit retry/fallback.
 * Once the first socket write is attempted the response remains sent, even
 * on partial writes or failure. Bodies with explicit lengths remain binary. */
OVE_NODISCARD int ove_httpd_resp_json(ove_httpd_resp_t *resp, int status, const char *json);

/** @brief Send an HTML response. */
OVE_NODISCARD int ove_httpd_resp_html(ove_httpd_resp_t *resp, int status, const char *html,
				      size_t len);

/** @brief Send a response with arbitrary C-string content type.
 * Returns OVE_ERR_NO_MEMORY if the complete header does not fit 256 bytes
 * including its terminator. No partial header is sent on this error. */
OVE_NODISCARD int ove_httpd_resp_send(ove_httpd_resp_t *resp, int status, const char *content_type,
				      const void *body, size_t len);

/** @brief Send a pre-gzipped response (adds Content-Encoding: gzip). */
OVE_NODISCARD int ove_httpd_resp_send_gz(ove_httpd_resp_t *resp, int status,
					 const char *content_type, const void *body, size_t len);

/** @brief Send a JSON error response.
 * Escaping must fit 191 bytes plus NUL; overflow returns OVE_ERR_NO_SPACE
 * before I/O. The message is never silently clipped. */
OVE_NODISCARD int ove_httpd_resp_error(ove_httpd_resp_t *resp, int status, const char *message);

/** Counted response metadata. Text spans exclude NUL; bodies remain binary.
 * Preparation errors leave the response unsent. Once I/O starts it remains
 * sent even if a partial write fails. NUL returns OVE_ERR_INVALID_PARAM;
 * complete header overflow returns OVE_ERR_NO_MEMORY. Metadata is borrowed
 * only during the call and need not be terminated. */
OVE_NODISCARD int ove_httpd_resp_send_n(ove_httpd_resp_t *resp, int status,
					const char *content_type, size_t content_type_len,
					const void *body, size_t len);
/** @brief Counted content type with gzip encoding; same validation,
 * header capacity and preparation/sent-state rules as ove_httpd_resp_send_n. */
OVE_NODISCARD int ove_httpd_resp_send_gz_n(ove_httpd_resp_t *resp, int status,
					   const char *content_type, size_t content_type_len,
					   const void *body, size_t len);
/** @brief Counted error text; NUL returns OVE_ERR_INVALID_PARAM and escaped
 * output over 191 bytes returns OVE_ERR_NO_SPACE before I/O. NULL+0 is empty.
 * The complete span is escaped without clipping; text is borrowed for the call. */
OVE_NODISCARD int ove_httpd_resp_error_n(ove_httpd_resp_t *resp, int status, const char *message,
					 size_t message_len);

/* ── WebSocket support ──────────────────────────────────────── */

#ifdef CONFIG_OVE_NET_HTTPD_WS

/** @brief Opaque WebSocket connection handle. */
typedef struct ove_httpd_ws_conn ove_httpd_ws_conn_t;

/**
 * @brief WebSocket message callback.
 *
 * Runs on the server's @c httpd thread, like the route handlers.
 * @param[in] conn Connection that sent the message.
 * @param[in] data Message payload (text or binary).
 * @param[in] len  Payload length in bytes.
 */
typedef void (*ove_httpd_ws_handler_t)(ove_httpd_ws_conn_t *conn, const void *data, size_t len);

/**
 * @brief WebSocket close callback.
 *
 * Runs on the server's @c httpd thread once for every connection that
 * closes: when the client closes it or breaks the protocol, on the poll
 * after a send to it fails, and at ove_httpd_stop().  The @p conn handle
 * stays valid until this returns; afterwards its slot can go to a new
 * client, so drop every copy of it here.
 *
 * @param[in] conn Connection that was closed.
 */
typedef void (*ove_httpd_ws_close_handler_t)(ove_httpd_ws_conn_t *conn);

/**
 * @brief Register a WebSocket route.
 *
 * When a client sends an HTTP upgrade request matching @p path, the
 * connection is upgraded to WebSocket.  Incoming messages are
 * dispatched to @p on_message.  The @p path string is copied.
 *
 * @param[in] path       URL path prefix (e.g. "/ws/log").
 * @param[in] on_message Callback for incoming messages (may be NULL).
 * @param[in] on_close   Callback when connection closes (may be NULL).
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM if @p path is NULL,
 *         OVE_ERR_NAME_TOO_LONG if an identifier exceeds its field, or
 *         OVE_ERR_NO_MEMORY if the route table is full.
 */
OVE_NODISCARD int ove_httpd_ws_route(const char *path, ove_httpd_ws_handler_t on_message,
				     ove_httpd_ws_close_handler_t on_close);

/**
 * @brief Send a text message to a WebSocket connection.
 *
 * Any thread may call it; frames from different threads never interleave.
 * If the send fails the connection is closing: later sends to it fail, and
 * its @c on_close runs on the @c httpd thread shortly after, which is when
 * @p conn stops being valid.  A frame the client does not take within a
 * second fails the send, and every other sender waits for it meanwhile.
 *
 * @param[in] conn Target connection.
 * @param[in] data Message payload.
 * @param[in] len  Payload length in bytes.
 * @return OVE_OK on success, OVE_ERR_NET_CLOSED if the connection is closing,
 *         or another negative error code if the send failed.
 */
OVE_NODISCARD int ove_httpd_ws_send(ove_httpd_ws_conn_t *conn, const void *data, size_t len);

/**
 * @brief Broadcast a text message to all WebSocket connections on a path.
 *
 * Any thread may call it.  A connection whose send fails is closing, as
 * for ove_httpd_ws_send().
 *
 * @param[in] path Path filter (NULL for all connections).
 * @param[in] data Message payload.
 * @param[in] len  Payload length in bytes.
 * @return Nonnegative count, or a negative validation error. A non-NULL
 *         path is limited to 63 bytes; NULL selects all, empty selects empty.
 */
int ove_httpd_ws_broadcast(const char *path, const void *data, size_t len);

/** @brief Return the number of active WebSocket connections. */
int ove_httpd_ws_active_count(void);

/* ── Internal — called by httpd accept loop ──────────────────────────── */

/** @brief Return non-zero if the HTTP headers request a WebSocket upgrade. */
int ove_httpd_ws_is_upgrade(const char *headers);

/** Counted path broadcast. A NULL path with zero length selects all clients;
 * an empty non-NULL path selects only that path. Negative errors are distinct
 * from a successful zero-connection count. Payload bytes are unchanged.
 * NUL or invalid pointer/length pairs return OVE_ERR_INVALID_PARAM; a path
 * over 63 bytes returns OVE_ERR_NAME_TOO_LONG, before any sends. */
OVE_NODISCARD int ove_httpd_ws_broadcast_n(const char *path, size_t path_len, const void *data,
					   size_t len);

/**
 * @brief Complete the WebSocket upgrade handshake on `sock`.
 *
 * Invoked by the httpd accept loop after `ove_httpd_ws_is_upgrade()` returns
 * true.  On success the connection is handed off to the WS subsystem.
 */
OVE_NODISCARD int ove_httpd_ws_handshake(const char *headers, size_t headers_len, const char *path,
					 ove_socket_t sock, ove_socket_storage_t *storage);

/** @brief Drive the WS subsystem from the httpd task's poll loop. */
void ove_httpd_ws_poll(void);

#endif /* CONFIG_OVE_NET_HTTPD_WS */

/* ── Log hook ────────────────────────────────────────────────── */

/**
 * @brief Feed a log line into the httpd log ring buffer.
 *
 * Call from the log output hook to capture lines for GET /api/log. The ring
 * keeps a 127-byte prefix; WebSocket clients receive the complete line.
 * This void adapter does not report validation or delivery failures.
 */
void ove_httpd_log_append(const char *line);
/** @brief Append counted text without a temporary input-size limit.
 * NUL or NULL with nonzero length returns OVE_ERR_INVALID_PARAM before
 * publication; NULL+0 is an empty line.
 * Retains a 127-byte ring prefix and broadcasts the full span with WS enabled.
 * OVE_OK reports validation/dispatch, not guaranteed ring or peer delivery. */
OVE_NODISCARD int ove_httpd_log_append_n(const char *line, size_t len);

#else /* !CONFIG_OVE_NET_HTTPD */

/** @cond INTERNAL */
OVE_NODISCARD static inline int ove_httpd_start(const void *cfg)
{
	(void)cfg;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_httpd_stop(void)
{
}
static inline void ove_httpd_register_builtin_routes(void)
{
}
static inline void ove_httpd_log_append(const char *line)
{
	(void)line;
}
OVE_NODISCARD static inline int ove_httpd_log_append_n(const char *line, size_t len)
{
	(void)line;
	(void)len;
	return OVE_ERR_NOT_SUPPORTED;
}
/** @endcond */

#endif /* CONFIG_OVE_NET_HTTPD */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* OVE_NET_HTTPD_H */
