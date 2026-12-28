/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_NET_MQTT_H
#define OVE_NET_MQTT_H

/**
 * @file net_mqtt.h
 * @defgroup ove_net_mqtt MQTT Client
 * @brief Lightweight MQTT 3.1.1 client for IoT pub/sub messaging.
 *
 * Supports CONNECT, PUBLISH (QoS 0/1), SUBSCRIBE, keep-alive, and
 * optional TLS.  Uses the oveRTOS socket layer for transport.
 *
 * @note Requires @c CONFIG_OVE_NET_MQTT (implies @c CONFIG_OVE_NET).
 *       When disabled every function is replaced by a no-op stub.
 * @{
 */

#include "ove/types.h"
#include "ove/net.h"
#include "ove_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief MQTT QoS level. */
typedef enum {
	OVE_MQTT_QOS0 = 0, /**< At most once. */
	OVE_MQTT_QOS1 = 1, /**< At least once. */
	/** Not a value; forces a 4-byte enum. */
	OVE_MQTT_QOS_MAX_ENUM = 0x7fffffff,
} ove_mqtt_qos_t;

/**
 * @brief MQTT message callback.
 *
 * Invoked synchronously by the MQTT API call that receives the packet
 * (usually @ref ove_mqtt_loop, but also an operation waiting for an ACK).
 * The client does not create a background callback thread. Topic/payload views
 * remain valid until this callback returns. The callback may disconnect its
 * client; it must not reconnect, deinit/destroy it, or start another packet
 * operation on that client before returning.
 * Each matching PUBLISH triggers at most one callback. With no stored
 * filters, all topics match.
 *
 * @param[in] topic       Topic string (not NUL-terminated).
 * @param[in] topic_len   Topic length in bytes.
 * @param[in] payload     Message payload.
 * @param[in] payload_len Payload length in bytes.
 * @param[in] user_data   Opaque pointer supplied at connect time.
 */
typedef void (*ove_mqtt_msg_cb)(const char *topic, size_t topic_len, const void *payload,
				size_t payload_len, void *user_data);

/**
 * @brief MQTT connection configuration.
 *
 * @note When @c use_tls is non-zero the broker certificate is verified
 *       against @c tls_ca_cert. If no CA cert is supplied the handshake
 *       refuses to continue unless @c tls_allow_insecure is also set.
 */
typedef struct {
	const char *host;      /**< Broker hostname or IP. */
	uint16_t port;	       /**< Broker port (1883 or 8883). */
	const char *client_id; /**< Client identifier. */
	const char *username;  /**< Username (may be NULL). */
	const char *password;  /**< Password (may be NULL). */
	uint16_t keep_alive_s; /**< Keep-alive in seconds. Zero selects 60. */
	int use_tls;	       /**< Non-zero to use TLS. */
	const unsigned char
		*tls_ca_cert;	/**< PEM/DER CA cert used when @c use_tls is set (may be NULL). */
	size_t tls_ca_cert_len; /**< Length of @c tls_ca_cert in bytes. */
	int tls_allow_insecure; /**< Non-zero to allow unverified TLS when @c tls_ca_cert is NULL. */
	ove_mqtt_msg_cb on_message; /**< Message callback. */
	void *user_data;	    /**< Opaque pointer for callback. */
} ove_mqtt_config_t;

#include "ove/storage.h"

#ifdef CONFIG_OVE_NET_MQTT

/**
 * @brief Initialise an MQTT client from caller-supplied storage.
 *
 * Storage must be fresh or previously deinitialized, remain at a stable address,
 * and outlive the client. Calls on one client require caller serialization,
 * including connect, packet operations, disconnect and destruction. All are
 * thread-context operations. Heap-mode buffers are acquired lazily on the first
 * admitted connect and retained for reuse until deinit; zero-heap buffers are
 * embedded in the storage.
 *
 * @param[out] client  Handle written on success.
 * @param[in]  storage Caller-allocated storage.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_mqtt_client_init(ove_mqtt_client_t *client,
				       ove_mqtt_client_storage_t *storage);

/**
 * @brief De-initialise an MQTT client.
 *
 * Closes any owned transport and frees retained heap buffers, including for a
 * live or failed connection. Call disconnect first to send a best-effort MQTT
 * farewell. Repeated deinit on still-valid caller storage is harmless. Do not
 * call from this client's callback or concurrently with another client call.
 *
 * @param[in] client Handle returned by ove_mqtt_client_init().
 */
void ove_mqtt_client_deinit(ove_mqtt_client_t client);

/**
 * @brief Connect to an MQTT broker.
 *
 * A refused or malformed clean-session CONNACK returns OVE_ERR_NOT_SUPPORTED.
 *
 * An established client returns OVE_ERR_BUSY without changing its connection,
 * callback, subscriptions or packet sequence. Disconnect before reconnecting.
 * Each credential must fit its 16-bit wire length, the whole CONNECT packet must
 * fit CONFIG_OVE_NET_MQTT_TX_BUF, and CONFIG_OVE_NET_MQTT_RX_BUF must be at least
 * four bytes. Invalid capacity/length is OVE_ERR_INVALID_PARAM; requesting TLS
 * when unavailable is OVE_ERR_NOT_SUPPORTED. Preflight errors have no allocation
 * or network effects. Later failures release the attempt's transport and keep
 * at most one reachable buffer pair for reuse. Success starts a clean session,
 * with a fresh callback/configuration and no old local subscription filters.
 * The serialization and callback rules of ove_mqtt_client_init() apply.
 *
 * @param[in] client MQTT client handle.
 * @param[in] cfg    Connection configuration.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_mqtt_connect(ove_mqtt_client_t client, const ove_mqtt_config_t *cfg);

/**
 * @brief Disconnect from the MQTT broker.
 *
 * Sends a best-effort farewell for an established session and releases any owned
 * transport even if that send fails. Repeated disconnect is harmless for a live
 * client. Buffers remain owned until deinit, so callback packet views survive a
 * disconnect until the callback returns. The caller serializes client calls;
 * disconnect is the permitted operation from the client's message callback.
 *
 * @param[in] client MQTT client handle.
 */
void ove_mqtt_disconnect(ove_mqtt_client_t client);

/**
 * @brief Publish a message.
 *
 * An empty topic, NULL payload with nonzero length or QoS outside 0 and 1
 * returns OVE_ERR_INVALID_PARAM before I/O. QoS 1 requires a matching PUBACK.
 * A malformed complete PUBACK returns OVE_ERR_NOT_SUPPORTED.
 *
 * @param[in] client      MQTT client handle.
 * @param[in] topic       Topic string (NUL-terminated).
 * @param[in] payload     Message payload.
 * @param[in] payload_len Payload length in bytes.
 * @param[in] qos         QoS level.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_mqtt_publish(ove_mqtt_client_t client, const char *topic, const void *payload,
				   size_t payload_len, ove_mqtt_qos_t qos);

/**
 * @brief Subscribe to a topic.
 *
 * Filters must be 1 to 63 bytes, QoS must be 0 or 1 and RX must hold five
 * bytes. Violations return OVE_ERR_INVALID_PARAM before I/O. A new filter
 * at CONFIG_OVE_NET_MQTT_MAX_SUBS returns OVE_ERR_NO_SPACE before I/O.
 * Resubscribing reuses the slot. Only a matching SUBACK granting at most
 * the requested QoS updates local filters. Refusal, excessive grants and
 * malformed complete SUBACKs return OVE_ERR_NOT_SUPPORTED.
 * Packets begun after SUBSCRIBE may match the pending filter before
 * SUBACK. A later refusal cannot undo callbacks already delivered.
 *
 * @param[in] client MQTT client handle.
 * @param[in] topic  Topic filter (NUL-terminated).
 * @param[in] qos    Maximum QoS level.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_mqtt_subscribe(ove_mqtt_client_t client, const char *topic,
				     ove_mqtt_qos_t qos);

/**
 * @brief Unsubscribe from a topic.
 *
 * Filters outside 1 to 63 bytes return OVE_ERR_INVALID_PARAM before I/O.
 * Only a matching UNSUBACK removes the exact local filter. A malformed
 * complete UNSUBACK returns OVE_ERR_NOT_SUPPORTED.
 *
 * @param[in] client MQTT client handle.
 * @param[in] topic  Topic filter (NUL-terminated).
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_mqtt_unsubscribe(ove_mqtt_client_t client, const char *topic);

/**
 * @brief Process incoming packets and send keep-alive pings.
 *
 * Call regularly. Each completed send restarts the keep-alive interval.
 * The client sends PINGREQ when due, even during ACK waits. A failed
 * ping closes the transport and returns the send error. The client
 * does not check for missing PINGRESP. Idle polls succeed. Receive
 * waits end by the next ping, subject to socket timing resolution.
 * Pings do not extend ACK budgets. Sends and callbacks can take longer.
 *
 * Drain complete buffered packets or read once and drain
 * the resulting batch. Partial packets survive timeouts. ACK waits retain
 * bytes after the reply. During either operation a malformed Remaining
 * Length or a packet exceeding CONFIG_OVE_NET_MQTT_RX_BUF closes the
 * transport and returns OVE_ERR_NOT_SUPPORTED.
 * A truncated or empty topic, missing or zero QoS 1 packet ID or QoS
 * above 1 has the same effect. The client sends PUBACK for inbound QoS 1
 * before delivery, even without a callback or matching filter. A failed
 * PUBACK closes the transport and returns the send error without delivery.
 *
 * @param[in] client     MQTT client handle.
 * @param[in] timeout_ns Maximum time to wait for incoming data.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_mqtt_loop(ove_mqtt_client_t client, uint64_t timeout_ns);

#ifdef OVE_HEAP_NET_MQTT
/**
 * @brief Heap-allocate and initialise an MQTT client.
 *
 * @param[out] client Handle written on success.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_mqtt_client_create(ove_mqtt_client_t *client);

/**
 * @brief Destroy a heap-allocated MQTT client.
 *
 * Performs complete deinit, including a live transport, then frees the client.
 * NULL is ignored; a destroyed non-NULL handle is invalid. Caller serialization
 * and the callback restrictions of ove_mqtt_client_init() apply.
 *
 * @param[in] client Handle returned by ove_mqtt_client_create().
 */
void ove_mqtt_client_destroy(ove_mqtt_client_t client);
#endif /* OVE_HEAP_NET_MQTT */

#else /* !CONFIG_OVE_NET_MQTT */

/** @cond INTERNAL */
#ifndef CONFIG_OVE_NET_MQTT
typedef struct {
	uint8_t _unused;
} ove_mqtt_client_storage_t;
#endif

OVE_NODISCARD static inline int ove_mqtt_client_init(ove_mqtt_client_t *client,
						     ove_mqtt_client_storage_t *storage)
{
	(void)client;
	(void)storage;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_mqtt_client_deinit(ove_mqtt_client_t client)
{
	(void)client;
}
OVE_NODISCARD static inline int ove_mqtt_connect(ove_mqtt_client_t client,
						 const ove_mqtt_config_t *cfg)
{
	(void)client;
	(void)cfg;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_mqtt_disconnect(ove_mqtt_client_t client)
{
	(void)client;
}
OVE_NODISCARD static inline int ove_mqtt_publish(ove_mqtt_client_t client, const char *topic,
						 const void *payload, size_t payload_len,
						 ove_mqtt_qos_t qos)
{
	(void)client;
	(void)topic;
	(void)payload;
	(void)payload_len;
	(void)qos;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_mqtt_subscribe(ove_mqtt_client_t client, const char *topic,
						   ove_mqtt_qos_t qos)
{
	(void)client;
	(void)topic;
	(void)qos;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_mqtt_unsubscribe(ove_mqtt_client_t client, const char *topic)
{
	(void)client;
	(void)topic;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_mqtt_loop(ove_mqtt_client_t client, uint64_t timeout_ns)
{
	(void)client;
	(void)timeout_ns;
	return OVE_ERR_NOT_SUPPORTED;
}
/** @endcond */

#endif /* CONFIG_OVE_NET_MQTT */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* OVE_NET_MQTT_H */
