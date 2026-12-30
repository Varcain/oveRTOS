/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_NET_HTTP_H
#define OVE_NET_HTTP_H

/**
 * @file net_http.h
 * @defgroup ove_net_http HTTP Client
 * @brief Portable HTTP/1.1 client for REST APIs.
 *
 * Supports GET and POST with optional TLS (when OVE_NET_TLS is enabled).
 * The client is portable C and delegates I/O to the socket/TLS layers.
 *
 * @note Requires @c CONFIG_OVE_NET_HTTP (implies @c CONFIG_OVE_NET).
 *       When disabled every function is replaced by a no-op stub.
 * @{
 */

#include "ove/types.h"
#include "ove/net.h"
#include "ove_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief HTTP method. */
typedef enum {
	OVE_HTTP_GET = 0,    /**< HTTP GET. */
	OVE_HTTP_POST = 1,   /**< HTTP POST. */
	OVE_HTTP_PUT = 2,    /**< HTTP PUT. */
	OVE_HTTP_DELETE = 3, /**< HTTP DELETE. */
	OVE_HTTP_PATCH = 4,  /**< HTTP PATCH. */
	/** Not a value; forces a 4-byte enum. */
	OVE_HTTP_METHOD_MAX_ENUM = 0x7fffffff,
} ove_http_method_t;

/**
 * @brief HTTP request header (name-value pair).
 */
typedef struct {
	const char *name;  /**< Header name (e.g. "Authorization"). */
	const char *value; /**< Header value (e.g. "Bearer token"). */
} ove_http_header_t;

/**
 * @brief HTTP response (returned by request functions).
 *
 * In heap builds the response owns its body and headers independently of
 * the client. With @c CONFIG_OVE_ZERO_HEAP both point into client storage.
 * Read or copy those bytes before the next request on that client (even
 * one that fails) or client deinitialisation, whichever comes first.
 * Call ove_http_response_free() when done, before reusing this output.
 */
typedef struct {
	int status;	    /**< HTTP status code (e.g. 200, 404). */
	char *body;	    /**< NUL-terminated response body. */
	size_t body_len;    /**< Body length in bytes (excluding NUL). */
	char *headers;	    /**< Raw response headers. */
	size_t headers_len; /**< Headers length in bytes. */
} ove_http_response_t;

#include "ove/storage.h"

#ifdef CONFIG_OVE_NET_HTTP

/**
 * @brief Initialise an HTTP client from caller-supplied storage.
 *
 * Keep the storage at a fixed address and exclusive to this client until
 * deinitialisation. Serialize requests and cleanup on each client.
 * In zero-heap builds the storage includes the response buffer and, with
 * @c CONFIG_OVE_NET_TLS, the TLS session. Use static storage on small stacks.
 *
 * @param[out] client  Handle written on success.
 * @param[in]  storage Caller-allocated storage.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_http_client_init(ove_http_client_t *client,
				       ove_http_client_storage_t *storage);

/**
 * @brief De-initialise an HTTP client.
 *
 * @param[in] client Handle returned by ove_http_client_init().
 */
void ove_http_client_deinit(ove_http_client_t client);

/**
 * @brief Perform an HTTP GET request.
 *
 * @param[in]  client HTTP client handle.
 * @param[in]  url    Full URL (e.g. "http://example.com/path").
 * @param[out] resp   Response filled on success.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_http_get(ove_http_client_t client, const char *url,
			       ove_http_response_t *resp);

/**
 * @brief Perform an HTTP POST request.
 *
 * @param[in]  client       HTTP client handle.
 * @param[in]  url          Full URL.
 * @param[in]  content_type Content-Type header value (e.g. "application/json").
 * @param[in]  body         Request body data.
 * @param[in]  body_len     Request body length in bytes.
 * @param[out] resp         Response filled on success.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_http_post(ove_http_client_t client, const char *url, const char *content_type,
				const void *body, size_t body_len, ove_http_response_t *resp);

/**
 * @brief Perform a generic HTTP request.
 *
 * @param[in]  client       HTTP client handle.
 * @param[in]  method       HTTP method.
 * @param[in]  url          Full URL.
 * @param[in]  content_type Content-Type (may be NULL for GET).
 * @param[in]  body         Request body (may be NULL).
 * @param[in]  body_len     Request body length.
 * @param[out] resp         Response filled on success.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_http_request(ove_http_client_t client, ove_http_method_t method,
				   const char *url, const char *content_type, const void *body,
				   size_t body_len, ove_http_response_t *resp);

/**
 * @brief Perform an HTTP request with custom headers.
 *
 * @param[in]  client       HTTP client handle.
 * @param[in]  method       HTTP method (GET, POST, PUT, DELETE, PATCH).
 * @param[in]  url          Full URL.
 * @param[in]  content_type Content-Type (may be NULL).
 * @param[in]  body         Request body (may be NULL).
 * @param[in]  body_len     Request body length.
 * @param[in]  headers      Array of extra request headers (may be NULL).
 * @param[in]  header_count Number of headers in the array.
 * @param[out] resp         Response filled on success.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_http_request_ex(ove_http_client_t client, ove_http_method_t method,
				      const char *url, const char *content_type, const void *body,
				      size_t body_len, const ove_http_header_t *headers,
				      size_t header_count, ove_http_response_t *resp);

/**
 * @brief Clear all response fields and free any heap-owned buffers.
 *
 * In zero-heap builds the client's buffer remains untouched.
 *
 * @param[in,out] resp Response to clear.
 */
void ove_http_response_free(ove_http_response_t *resp);

/**
 * @brief Configure the process-wide TLS policy for HTTPS requests.
 *
 * HTTPS requests fail closed without a CA unless @p allow_insecure is set.
 * Call from thread context only. Each request snapshots the policy once
 * before the handshake. This call and ove_http_set_client_cert() update
 * it separately, so a request can see the state between calls.
 * Keep the borrowed CA alive and unchanged until replaced or cleared
 * and all requests using it have finished.
 *
 * @param[in] ca_cert        PEM/DER CA certificate to verify the peer against
 *                           (NULL clears it).
 * @param[in] ca_cert_len    Length of @p ca_cert in bytes (incl. NUL for PEM).
 * @param[in] allow_insecure Non-zero permits unverified TLS (no CA) — do not
 *                           use in production.
 */
void ove_http_set_tls(const unsigned char *ca_cert, size_t ca_cert_len, int allow_insecure);

/**
 * @brief Set the process-wide client certificate for HTTPS (mutual TLS).
 *
 * Presented to servers that ask for one. Call from thread context only.
 * The pair updates together, independently of ove_http_set_tls(). Keep
 * both borrowed buffers alive and unchanged until replaced or cleared
 * and all requests using them have finished.
 *
 * A PEM certificate may hold a chain, leaf first; DER holds one certificate.
 * The certificate or chain goes out in one TLS record, so it must fit
 * CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN (4 KB by default; a longer one fails
 * every handshake).  The key must be an unencrypted RSA or EC key.  A PEM
 * length counts its terminating NUL, as mbedTLS requires.  Whether the key
 * matches the certificate is checked when a request connects, which then
 * fails with @c OVE_ERR_INVALID_PARAM.
 *
 * @param[in] cert      PEM or DER client certificate, or NULL with @p key
 *                      NULL to stop presenting one.
 * @param[in] cert_len  Length of @p cert in bytes.
 * @param[in] key       PEM or DER private key for @p cert.
 * @param[in] key_len   Length of @p key in bytes.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM when only one of the
 *         two is given (or given with a zero length), or
 *         @c OVE_ERR_NOT_SUPPORTED without @c CONFIG_OVE_NET_TLS.
 */
OVE_NODISCARD int ove_http_set_client_cert(const unsigned char *cert, size_t cert_len,
					   const unsigned char *key, size_t key_len);

#ifdef OVE_HEAP_NET_HTTP
/**
 * @brief Heap-allocate and initialise an HTTP client.
 *
 * @param[out] client Handle written on success.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_http_client_create(ove_http_client_t *client);

/**
 * @brief Destroy a heap-allocated HTTP client.
 *
 * @param[in] client Handle returned by ove_http_client_create().
 */
void ove_http_client_destroy(ove_http_client_t client);
#endif /* OVE_HEAP_NET_HTTP */

#else /* !CONFIG_OVE_NET_HTTP */

/** @cond INTERNAL */
#ifndef CONFIG_OVE_NET_HTTP
typedef struct {
	uint8_t _unused;
} ove_http_client_storage_t;
#endif

OVE_NODISCARD static inline int ove_http_client_init(ove_http_client_t *client,
						     ove_http_client_storage_t *storage)
{
	(void)client;
	(void)storage;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_http_client_deinit(ove_http_client_t client)
{
	(void)client;
}
OVE_NODISCARD static inline int ove_http_get(ove_http_client_t client, const char *url,
					     ove_http_response_t *resp)
{
	(void)client;
	(void)url;
	(void)resp;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_http_post(ove_http_client_t client, const char *url,
					      const char *content_type, const void *body,
					      size_t body_len, ove_http_response_t *resp)
{
	(void)client;
	(void)url;
	(void)content_type;
	(void)body;
	(void)body_len;
	(void)resp;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_http_request(ove_http_client_t client, ove_http_method_t method,
						 const char *url, const char *content_type,
						 const void *body, size_t body_len,
						 ove_http_response_t *resp)
{
	(void)client;
	(void)method;
	(void)url;
	(void)content_type;
	(void)body;
	(void)body_len;
	(void)resp;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_http_request_ex(ove_http_client_t client,
						    ove_http_method_t method, const char *url,
						    const char *content_type, const void *body,
						    size_t body_len,
						    const ove_http_header_t *headers,
						    size_t header_count, ove_http_response_t *resp)
{
	(void)client;
	(void)method;
	(void)url;
	(void)content_type;
	(void)body;
	(void)body_len;
	(void)headers;
	(void)header_count;
	(void)resp;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_http_response_free(ove_http_response_t *resp)
{
	(void)resp;
}
static inline void ove_http_set_tls(const unsigned char *ca_cert, size_t ca_cert_len,
				    int allow_insecure)
{
	(void)ca_cert;
	(void)ca_cert_len;
	(void)allow_insecure;
}
OVE_NODISCARD static inline int ove_http_set_client_cert(const unsigned char *cert, size_t cert_len,
							 const unsigned char *key, size_t key_len)
{
	(void)cert;
	(void)cert_len;
	(void)key;
	(void)key_len;
	return OVE_ERR_NOT_SUPPORTED;
}
/** @endcond */

#endif /* CONFIG_OVE_NET_HTTP */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* OVE_NET_HTTP_H */
