/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * Portable MQTT 3.1.1 client.
 *
 * Implements the MQTT 3.1.1 packet format and state machine.
 * Uses oveRTOS socket (and optionally TLS) for transport.
 * Lives in backends/common/ because it has no platform-specific code.
 */

#include "ove/ove.h"
#include "ove/net_mqtt.h"
#include "ove_backend_common.h"
#include "ove_mqtt_topic.h"
#include "ove_net_tls_internal.h"

#include <string.h>

/* ---------- MQTT packet types ---------- */

#define MQTT_CONNECT 0x10
#define MQTT_CONNACK 0x20
#define MQTT_PUBLISH 0x30
#define MQTT_PUBACK 0x40
#define MQTT_SUBSCRIBE 0x82
#define MQTT_SUBACK 0x90
#define MQTT_UNSUBSCRIBE 0xA2
#define MQTT_UNSUBACK 0xB0
#define MQTT_PINGREQ 0xC0
#define MQTT_DISCONNECT 0xE0

#ifndef CONFIG_OVE_NET_MQTT_TX_BUF
#define CONFIG_OVE_NET_MQTT_TX_BUF 512
#endif

/* ---------- I/O helpers ---------- */

static uint64_t mqtt_last_tx_ns(const struct ove_mqtt_client *c)
{
	return ((uint64_t)c->last_tx_ns_hi << 32) | c->last_tx_ns_lo;
}

static void mqtt_set_last_tx_ns(struct ove_mqtt_client *c, uint64_t ns)
{
	c->last_tx_ns_lo = (uint32_t)ns;
	c->last_tx_ns_hi = (uint32_t)(ns >> 32);
}

/* Sends the whole packet: a TLS record (4 KB, see ove_mbedtls_config.h) or
 * a socket can take less than asked. */
static int mqtt_send(struct ove_mqtt_client *c, const void *data, size_t len)
{
	const uint8_t *p = data;
	while (len > 0) {
		size_t sent = 0;
		int ret;
#ifdef CONFIG_OVE_NET_TLS
		if (c->tls)
			ret = ove_tls_send(c->tls, p, len, &sent);
		else
#endif
			ret = ove_socket_send(c->sock, p, len, &sent);
		if (ret != OVE_OK)
			return ret;
		if (sent == 0)
			return OVE_ERR_NET_CLOSED;
		p += sent;
		len -= sent;
	}
	mqtt_set_last_tx_ns(c, ove_time_now_steady_ns());
	return OVE_OK;
}

static uint64_t mqtt_until_ping(struct ove_mqtt_client *c, uint64_t now)
{
	uint64_t interval = OVE_SEC(c->keep_alive_s);
	uint64_t elapsed = now - mqtt_last_tx_ns(c);
	return elapsed < interval ? interval - elapsed : 0;
}

static int mqtt_recv(struct ove_mqtt_client *c, void *buf, size_t len, size_t *received,
		     uint64_t timeout_ns, const uint64_t *ack_start, int *capped)
{
	if (capped)
		*capped = 0;
	uint64_t now = ove_time_now_steady_ns();
	if (ack_start) {
		uint64_t elapsed = now - *ack_start;
		if (elapsed >= timeout_ns)
			return OVE_ERR_TIMEOUT;
		timeout_ns -= elapsed;
	}
	if (c->connected) {
		uint64_t until_ping = mqtt_until_ping(c, now);
		if (until_ping < timeout_ns) {
			timeout_ns = until_ping;
			if (capped)
				*capped = 1;
		}
	}
#ifdef CONFIG_OVE_NET_TLS
	if (c->tls)
		return ove_tls_recv_timed(c->tls, buf, len, received, timeout_ns);
#endif
	return ove_socket_recv(c->sock, buf, len, received, timeout_ns);
}

/* ---------- Encoding helpers ---------- */

static size_t encode_remaining_length(uint8_t *buf, size_t len)
{
	size_t i = 0;
	do {
		uint8_t byte = (uint8_t)(len % 128);
		len /= 128;
		if (len > 0)
			byte |= 0x80;
		buf[i++] = byte;
	} while (len > 0);
	return i;
}

/* Number of bytes encode_remaining_length() writes for `len` (the MQTT
 * Remaining Length varint width: 1..4 bytes). */
static size_t remaining_length_bytes(size_t len)
{
	size_t n = 1;
	while (len >= 128) {
		len /= 128;
		n++;
	}
	return n;
}

/* True if a packet whose Remaining Length is `remaining` fits c->tx_buf:
 * 1 (fixed header) + Remaining Length varint + the Remaining Length bytes. */
static int mqtt_tx_frame_fits(size_t capacity, size_t remaining)
{
	return 1 + remaining_length_bytes(remaining) + remaining <= capacity;
}

/*
 * Decode an MQTT Remaining Length varint (MQTT 3.1.1 §2.2.3).
 * The spec caps the encoding at 4 bytes (max value 268,435,455).
 * Returns the number of bytes consumed, or 0 for incomplete or malformed input.
 */
static size_t decode_remaining_length(const uint8_t *buf, size_t buflen, size_t *value)
{
	*value = 0;
	size_t multiplier = 1;
	for (size_t i = 0; i < 4; i++) {
		if (i >= buflen)
			return 0;
		uint8_t b = buf[i];
		*value += (b & 0x7F) * multiplier;
		if ((b & 0x80) == 0)
			return i + 1;
		multiplier *= 128;
	}
	/* 4th byte still had the continuation bit — malformed per spec. */
	return 0;
}

static void put_u16(uint8_t *buf, uint16_t val)
{
	buf[0] = (uint8_t)(val >> 8);
	buf[1] = (uint8_t)(val & 0xFF);
}

static uint16_t get_u16(const uint8_t *buf)
{
	return (uint16_t)((buf[0] << 8) | buf[1]);
}

/* ---------- MQTT wildcard topic matching ---------- */

/*
 * Filter matching lives in ove_mqtt_topic.c so unit tests can link it
 * without pulling in the full MQTT client and its socket/TLS deps.
 */

static int mqtt_any_sub_matches(struct ove_mqtt_client *c, const char *topic, size_t tlen)
{
	/* No filters stored → accept all (backward compat) */
	if (c->sub_count == 0)
		return 1;

	for (unsigned int i = 0; i < c->sub_count; i++) {
		if (ove_mqtt_topic_matches(c->sub_filters[i], strlen(c->sub_filters[i]), topic,
					   tlen))
			return 1;
	}
	return 0;
}

/* ---------- Internal: dispatch incoming PUBLISH ---------- */

struct pending_filter {
	const char *bytes;
	size_t len;
};

static int dispatch_publish(struct ove_mqtt_client *c, const uint8_t *pkt, size_t hdr_bytes,
			    size_t pkt_len, const struct pending_filter *pending)
{
	/* The complete frame is buffered. Check every field against its end. */
	const uint8_t *ptr = pkt + hdr_bytes;
	const uint8_t *end = pkt + pkt_len;

	if ((size_t)(end - ptr) < 2)
		return OVE_ERR_NOT_SUPPORTED;
	uint16_t tlen = get_u16(ptr);
	ptr += 2;

	if (!tlen || (size_t)(end - ptr) < tlen)
		return OVE_ERR_NOT_SUPPORTED;
	const char *topic = (const char *)ptr;
	ptr += tlen;

	uint8_t qos = (pkt[0] >> 1) & 0x03;
	if (qos > 1)
		return OVE_ERR_NOT_SUPPORTED;
	if (qos == 1) {
		if ((size_t)(end - ptr) < 2 || !get_u16(ptr))
			return OVE_ERR_NOT_SUPPORTED;
		uint8_t ack[4] = {MQTT_PUBACK, 0x02, ptr[0], ptr[1]};
		ptr += 2;
		int ret = mqtt_send(c, ack, sizeof(ack));
		if (ret != OVE_OK)
			return ret;
	}

	size_t payload_len = (size_t)(end - ptr);

	if (c->on_message &&
	    (mqtt_any_sub_matches(c, topic, tlen) ||
	     (pending && ove_mqtt_topic_matches(pending->bytes, pending->len, topic, tlen))))
		c->on_message(topic, tlen, ptr, payload_len, c->user_data);
	return OVE_OK;
}

static void mqtt_release_transport(struct ove_mqtt_client *c);

static int mqtt_ping(struct ove_mqtt_client *c)
{
	const uint8_t ping[] = {MQTT_PINGREQ, 0};
	int ret = mqtt_send(c, ping, sizeof(ping));
	if (ret != OVE_OK)
		mqtt_release_transport(c);
	return ret;
}

static int mqtt_consume(struct ove_mqtt_client *c, size_t count, int result)
{
	c->rx_used -= count;
	if (count && c->rx_used)
		memmove(c->rx_buf, c->rx_buf + count, c->rx_used);
	return result;
}

/* A zero expected type drains buffered packets or reads one batch for loop. */
static int mqtt_wait_for(struct ove_mqtt_client *c, uint8_t expected_type, uint16_t id,
			 ove_mqtt_qos_t qos, uint64_t timeout_ns,
			 const struct pending_filter *pending)
{
	/* A packet begun before this request cannot acknowledge it or use its filter. */
	size_t stale = c->rx_used;
	uint64_t start = expected_type ? ove_time_now_steady_ns() : 0;
	int received = 0;
	for (;;) {
		size_t offset = 0;
		while (offset < c->rx_used) {
			const uint8_t *pkt = c->rx_buf + offset;
			size_t available = c->rx_used - offset;
			size_t remaining = 0;
			size_t width = decode_remaining_length(pkt + 1, available - 1, &remaining);
			size_t pkt_len = 1 + width + remaining;
			if ((!width && (available >= 5 || available == c->rx_size)) ||
			    pkt_len > c->rx_size) {
				mqtt_release_transport(c);
				return OVE_ERR_NOT_SUPPORTED;
			}
			if (!width || pkt_len > available)
				break;

			uint8_t pkt_type = pkt[0] & 0xF0;
			int eligible = offset >= stale;
			offset += pkt_len;
			if (expected_type && eligible && pkt_type == expected_type) {
				size_t body = pkt_type == MQTT_SUBACK ? 3 : 2;
				if (pkt[0] != expected_type || width != 1 || remaining != body ||
				    get_u16(pkt + 2) == 0 ||
				    (pkt_type == MQTT_SUBACK && pkt[4] > 2 && pkt[4] != 0x80))
					return mqtt_consume(c, offset, OVE_ERR_NOT_SUPPORTED);
				if (get_u16(pkt + 2) == id) {
					int refused = pkt_type == MQTT_SUBACK && pkt[4] > qos;
					mqtt_consume(c, offset, OVE_OK);
					if (refused)
						return OVE_ERR_NOT_SUPPORTED;
					if (!mqtt_until_ping(c, ove_time_now_steady_ns()))
						return mqtt_ping(c);
					return OVE_OK;
				}
			}

			if (pkt_type == MQTT_PUBLISH) {
				int ret = dispatch_publish(c, pkt, 1 + width, pkt_len,
							   eligible ? pending : NULL);
				if (ret != OVE_OK) {
					mqtt_release_transport(c);
					return ret;
				}
				if (!c->connected)
					return expected_type ? OVE_ERR_NET_CLOSED : OVE_OK;
			}
		}

		mqtt_consume(c, offset, OVE_OK);
		stale = stale > offset ? stale - offset : 0;
		if (!mqtt_until_ping(c, ove_time_now_steady_ns())) {
			int ret = mqtt_ping(c);
			if (ret != OVE_OK)
				return ret;
			if (!expected_type)
				timeout_ns = 0;
		}
		if (!expected_type && (offset || received))
			return OVE_OK;
		size_t got = 0;
		int capped = 0;
		int ret = mqtt_recv(c, c->rx_buf + c->rx_used, c->rx_size - c->rx_used, &got,
				    timeout_ns, expected_type ? &start : NULL, &capped);
		if (ret == OVE_ERR_TIMEOUT) {
			uint64_t now = ove_time_now_steady_ns();
			if (!mqtt_until_ping(c, now)) {
				ret = mqtt_ping(c);
				if (ret != OVE_OK || !expected_type)
					return ret;
				if (ove_time_now_steady_ns() - start >= timeout_ns)
					return OVE_ERR_TIMEOUT;
				/* Resume the ACK wait with its original start time. */
				continue;
			}
			if (!expected_type)
				return OVE_OK;
			if (capped && now - start < timeout_ns)
				continue;
			return OVE_ERR_TIMEOUT;
		}
#ifdef CONFIG_OVE_NET_TLS
		/* Only a receive timeout leaves the TLS read resumable after an error. */
		if (c->tls && ret != OVE_OK)
			mqtt_release_transport(c);
#endif
		if (ret != OVE_OK)
			return ret;
		if (!got)
			return OVE_ERR_NET_CLOSED;
		c->rx_used += got;
		received = 1;
	}
}

/* Transport ownership is independent of receiving CONNACK. Buffers remain
 * client-owned so a synchronous callback may disconnect and keep its view. */
static void mqtt_release_transport(struct ove_mqtt_client *c)
{
	c->connected = 0;
	c->rx_used = 0;
#ifdef CONFIG_OVE_NET_TLS
	if (c->tls) {
		ove_tls_deinit(c->tls);
		c->tls = NULL;
	}
#endif
	if (c->sock) {
		ove_socket_close(c->sock);
		c->sock = NULL;
	}
}

/* ---------- MQTT client ---------- */

int ove_mqtt_client_init(ove_mqtt_client_t *client, ove_mqtt_client_storage_t *storage)
{
	if (!client || !storage)
		return OVE_ERR_INVALID_PARAM;
	struct ove_mqtt_client *c = (struct ove_mqtt_client *)storage;
	memset(c, 0, sizeof(*c));
	*client = c;
	return OVE_OK;
}

void ove_mqtt_client_deinit(ove_mqtt_client_t client)
{
	if (client) {
		mqtt_release_transport(client);
#ifndef CONFIG_OVE_ZERO_HEAP
		if (client->rx_buf)
			OVE_BACKEND_FREE(client->rx_buf);
		if (client->tx_buf)
			OVE_BACKEND_FREE(client->tx_buf);
#endif
		memset(client, 0, sizeof(*client));
	}
}

#ifndef CONFIG_OVE_ZERO_HEAP
int ove_mqtt_client_create(ove_mqtt_client_t *client)
{
	if (!client)
		return OVE_ERR_INVALID_PARAM;
	struct ove_mqtt_client *c = OVE_BACKEND_MALLOC(sizeof(*c));
	if (!c)
		return OVE_ERR_NO_MEMORY;
	memset(c, 0, sizeof(*c));
	*client = c;
	return OVE_OK;
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

#ifndef CONFIG_OVE_ZERO_HEAP
void ove_mqtt_client_destroy(ove_mqtt_client_t client)
{
	if (client) {
		ove_mqtt_client_deinit(client);
		OVE_BACKEND_FREE(client);
	}
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

int ove_mqtt_connect(ove_mqtt_client_t client, const ove_mqtt_config_t *cfg)
{
	if (!client || !cfg || !cfg->host || !cfg->client_id)
		return OVE_ERR_INVALID_PARAM;
	struct ove_mqtt_client *c = client;

	if (c->connected)
		return OVE_ERR_BUSY;
#ifndef CONFIG_OVE_NET_TLS
	if (cfg->use_tls)
		return OVE_ERR_NOT_SUPPORTED;
#endif

	size_t cid_len = strlen(cfg->client_id);
	size_t usr_len = cfg->username ? strlen(cfg->username) : 0;
	size_t pwd_len = cfg->password ? strlen(cfg->password) : 0;
	if (cid_len > UINT16_MAX || usr_len > UINT16_MAX || pwd_len > UINT16_MAX)
		return OVE_ERR_INVALID_PARAM;

#ifdef CONFIG_OVE_ZERO_HEAP
	size_t rx_size = sizeof(c->_rx_buf);
#else
#ifdef CONFIG_OVE_NET_MQTT_RX_BUF
	size_t rx_size = CONFIG_OVE_NET_MQTT_RX_BUF;
#else
	size_t rx_size = 1024;
#endif
#endif
	size_t tx_size = CONFIG_OVE_NET_MQTT_TX_BUF;
	/* Include every prefix and the variable-width fixed header before any
	 * allocation or transport operation. Each bounded field fits size_t. */
	size_t remaining = 10 + 2 + cid_len;
	uint8_t flags = 0x02; /* clean session */
	if (cfg->username) {
		flags |= 0x80;
		remaining += 2 + usr_len;
	}
	if (cfg->password) {
		flags |= 0x40;
		remaining += 2 + pwd_len;
	}
	if (rx_size < 4 || !mqtt_tx_frame_fits(tx_size, remaining))
		return OVE_ERR_INVALID_PARAM;

#ifdef CONFIG_OVE_ZERO_HEAP
	c->rx_buf = c->_rx_buf;
	c->tx_buf = c->_tx_buf;
#else
	/* Publish only a complete pair, then reuse it until client deinit. */
	if (!c->rx_buf) {
		uint8_t *rx = OVE_BACKEND_MALLOC(rx_size);
		uint8_t *tx = OVE_BACKEND_MALLOC(tx_size);
		if (!rx || !tx) {
			OVE_BACKEND_FREE(rx);
			OVE_BACKEND_FREE(tx);
			return OVE_ERR_NO_MEMORY;
		}
		c->rx_buf = rx;
		c->tx_buf = tx;
	}
#endif
	c->rx_size = rx_size;
	uint16_t keep_alive_s = cfg->keep_alive_s ? cfg->keep_alive_s : 60;

	/* DNS resolve */
	ove_sockaddr_t addr;
	int ret = ove_dns_resolve(cfg->host, &addr, OVE_MS(10000));
	if (ret != OVE_OK)
		goto fail;
	addr.port = cfg->port;

	/* Open socket (use embedded storage so it survives function return) */
	ret = ove_socket_open(&c->sock, &c->sock_storage, OVE_AF_INET, OVE_SOCK_STREAM);
	if (ret != OVE_OK)
		goto fail;
	ret = ove_socket_connect(c->sock, &addr, OVE_MS(10000));
	if (ret != OVE_OK)
		goto fail;

#ifdef CONFIG_OVE_NET_TLS
	if (cfg->use_tls) {
		ove_tls_t tls = NULL;
		ret = ove_tls_init(&tls, &c->tls_storage);
		if (ret != OVE_OK)
			goto fail;
		c->tls = tls;
		ove_tls_config_t tls_cfg = {
			.ca_cert = cfg->tls_ca_cert,
			.ca_cert_len = cfg->tls_ca_cert_len,
			.hostname = cfg->host,
			.allow_insecure = cfg->tls_allow_insecure,
		};
		ret = ove_tls_handshake(tls, c->sock, &tls_cfg);
		if (ret != OVE_OK)
			goto fail;
	}
#endif

	/* Build CONNECT packet */
	uint8_t *p = c->tx_buf;
	*p++ = MQTT_CONNECT;
	p += encode_remaining_length(p, remaining);

	/* Protocol name */
	put_u16(p, 4);
	p += 2;
	/* NOLINTNEXTLINE(bugprone-not-null-terminated-result): length-prefixed on the wire */
	memcpy(p, "MQTT", 4);
	p += 4;
	*p++ = 0x04; /* protocol level 3.1.1 */
	*p++ = flags;
	put_u16(p, keep_alive_s);
	p += 2;

	/* Client ID */
	put_u16(p, (uint16_t)cid_len);
	p += 2;
	memcpy(p, cfg->client_id, cid_len);
	p += cid_len;

	/* Username */
	if (cfg->username) {
		put_u16(p, (uint16_t)usr_len);
		p += 2;
		memcpy(p, cfg->username, usr_len);
		p += usr_len;
	}
	/* Password */
	if (cfg->password) {
		put_u16(p, (uint16_t)pwd_len);
		p += 2;
		memcpy(p, cfg->password, pwd_len);
		p += pwd_len;
	}

	ret = mqtt_send(c, c->tx_buf, (size_t)(p - c->tx_buf));
	if (ret != OVE_OK)
		goto fail;

	const uint8_t accepted[] = {MQTT_CONNACK, 2, 0, 0};
	uint64_t start = ove_time_now_steady_ns();
	for (size_t used = 0; used < sizeof(accepted);) {
		size_t got = 0;
		ret = mqtt_recv(c, c->rx_buf + used, sizeof(accepted) - used, &got, OVE_MS(10000),
				&start, NULL);
		if (used && ret == OVE_ERR_TIMEOUT)
			ret = OVE_ERR_NOT_SUPPORTED;
		if (ret != OVE_OK)
			goto fail;
		if (!got || memcmp(c->rx_buf + used, accepted + used, got) != 0) {
			ret = OVE_ERR_NOT_SUPPORTED;
			goto fail;
		}
		used += got;
	}

	c->keep_alive_s = keep_alive_s;
	c->on_message = cfg->on_message;
	c->user_data = cfg->user_data;
	c->pkt_id = 1;
	c->sub_count = 0;
	c->connected = 1;
	return OVE_OK;

fail:
	mqtt_release_transport(c);
	return ret;
}

void ove_mqtt_disconnect(ove_mqtt_client_t client)
{
	if (!client)
		return;
	struct ove_mqtt_client *c = client;
	if (c->connected) {
		uint8_t pkt[2] = {MQTT_DISCONNECT, 0x00};
		(void)mqtt_send(c, pkt, sizeof(pkt));
#ifdef CONFIG_OVE_NET_TLS
		if (c->tls)
			ove_tls_close(c->tls);
#endif
	}
	mqtt_release_transport(c);
}

static uint16_t mqtt_next_id(struct ove_mqtt_client *c)
{
	uint16_t id = c->pkt_id++;
	if (c->pkt_id == 0)
		c->pkt_id = 1;
	return id;
}

int ove_mqtt_publish(ove_mqtt_client_t client, const char *topic, const void *payload,
		     size_t payload_len, ove_mqtt_qos_t qos)
{
	if (!client || !topic || !client->connected)
		return OVE_ERR_INVALID_PARAM;
	struct ove_mqtt_client *c = client;

	size_t topic_len = strlen(topic);
	if (!topic_len || topic_len > 0xFFFF || (!payload && payload_len) ||
	    (qos != OVE_MQTT_QOS0 && qos != OVE_MQTT_QOS1))
		return OVE_ERR_INVALID_PARAM;
	/* Reject a payload that can't fit the TX buffer up front — this also
	 * keeps `remaining` below from overflowing size_t (topic_len <= 0xFFFF,
	 * tx_size is small). */
	if (payload_len > CONFIG_OVE_NET_MQTT_TX_BUF)
		return OVE_ERR_INVALID_PARAM;
	size_t remaining = 2 + topic_len + payload_len;
	if (qos == OVE_MQTT_QOS1)
		remaining += 2; /* packet ID */

	/* Ensure the whole assembled frame fits before writing into tx_buf. */
	if (!mqtt_tx_frame_fits(CONFIG_OVE_NET_MQTT_TX_BUF, remaining))
		return OVE_ERR_INVALID_PARAM;

	uint8_t *p = c->tx_buf;
	*p = MQTT_PUBLISH;
	if (qos == OVE_MQTT_QOS1)
		*p |= 0x02;
	p++;
	p += encode_remaining_length(p, remaining);

	put_u16(p, (uint16_t)topic_len);
	p += 2;
	/* NOLINTNEXTLINE(bugprone-not-null-terminated-result): length-prefixed on the wire */
	memcpy(p, topic, topic_len);
	p += topic_len;

	uint16_t id = 0;
	if (qos == OVE_MQTT_QOS1) {
		id = mqtt_next_id(c);
		put_u16(p, id);
		p += 2;
	}

	if (payload_len > 0) {
		memcpy(p, payload, payload_len);
		p += payload_len;
	}

	int ret = mqtt_send(c, c->tx_buf, (size_t)(p - c->tx_buf));
	if (ret != OVE_OK)
		return ret;

	/* Wait for PUBACK on QoS 1 */
	if (qos == OVE_MQTT_QOS1) {
		ret = mqtt_wait_for(c, MQTT_PUBACK, id, qos, OVE_MS(5000), NULL);
		if (ret != OVE_OK)
			return ret;
	}

	return OVE_OK;
}

static unsigned int mqtt_filter_slot(const struct ove_mqtt_client *c, const char *topic)
{
	unsigned int slot = 0;
	while (slot < c->sub_count && strcmp(c->sub_filters[slot], topic) != 0)
		++slot;
	return slot;
}

int ove_mqtt_subscribe(ove_mqtt_client_t client, const char *topic, ove_mqtt_qos_t qos)
{
	if (!client || !topic || !client->connected)
		return OVE_ERR_INVALID_PARAM;
	struct ove_mqtt_client *c = client;

	size_t topic_len = strlen(topic);
	if (!topic_len || topic_len >= sizeof(c->sub_filters[0]) || c->rx_size < 5 ||
	    (qos != OVE_MQTT_QOS0 && qos != OVE_MQTT_QOS1))
		return OVE_ERR_INVALID_PARAM;
	size_t remaining = 2 + 2 + topic_len + 1; /* pkt_id + topic + qos */
	if (!mqtt_tx_frame_fits(CONFIG_OVE_NET_MQTT_TX_BUF, remaining))
		return OVE_ERR_INVALID_PARAM;

	unsigned int slot = mqtt_filter_slot(c, topic);
	if (slot == CONFIG_OVE_NET_MQTT_MAX_SUBS)
		return OVE_ERR_NO_SPACE;

	uint8_t *p = c->tx_buf;
	*p++ = MQTT_SUBSCRIBE;
	p += encode_remaining_length(p, remaining);

	uint16_t id = mqtt_next_id(c);
	put_u16(p, id);
	p += 2;

	put_u16(p, (uint16_t)topic_len);
	p += 2;
	const uint8_t *sent_filter = p;
	/* NOLINTNEXTLINE(bugprone-not-null-terminated-result): length-prefixed on the wire */
	memcpy(p, topic, topic_len);
	p += topic_len;
	*p++ = (uint8_t)qos;

	int ret = mqtt_send(c, c->tx_buf, (size_t)(p - c->tx_buf));
	if (ret != OVE_OK)
		return ret;

	/* The broker can publish to this filter before sending SUBACK. */
	const struct pending_filter pending = {(const char *)sent_filter, topic_len};
	ret = mqtt_wait_for(c, MQTT_SUBACK, id, qos, OVE_MS(5000), &pending);
	if (ret != OVE_OK)
		return ret;

	/* Keep the bytes sent even if a callback changed the caller's string. */
	if (slot == c->sub_count) {
		memcpy(c->sub_filters[slot], sent_filter, topic_len);
		c->sub_filters[slot][topic_len] = '\0';
		c->sub_count++;
	}

	return OVE_OK;
}

int ove_mqtt_unsubscribe(ove_mqtt_client_t client, const char *topic)
{
	if (!client || !topic || !client->connected)
		return OVE_ERR_INVALID_PARAM;
	struct ove_mqtt_client *c = client;

	size_t topic_len = strlen(topic);
	if (!topic_len || topic_len >= sizeof(c->sub_filters[0]))
		return OVE_ERR_INVALID_PARAM;
	size_t remaining = 2 + 2 + topic_len; /* pkt_id + topic */
	if (!mqtt_tx_frame_fits(CONFIG_OVE_NET_MQTT_TX_BUF, remaining))
		return OVE_ERR_INVALID_PARAM;

	unsigned int slot = mqtt_filter_slot(c, topic);
	uint8_t *p = c->tx_buf;
	*p++ = MQTT_UNSUBSCRIBE;
	p += encode_remaining_length(p, remaining);

	uint16_t id = mqtt_next_id(c);
	put_u16(p, id);
	p += 2;

	put_u16(p, (uint16_t)topic_len);
	p += 2;
	/* NOLINTNEXTLINE(bugprone-not-null-terminated-result): length-prefixed on the wire */
	memcpy(p, topic, topic_len);
	p += topic_len;

	int ret = mqtt_send(c, c->tx_buf, (size_t)(p - c->tx_buf));
	if (ret != OVE_OK)
		return ret;

	/* Wait for UNSUBACK */
	ret = mqtt_wait_for(c, MQTT_UNSUBACK, id, OVE_MQTT_QOS0, OVE_MS(2000), NULL);
	if (ret != OVE_OK)
		return ret;

	/* Remove filter from subscription table */
	if (slot < c->sub_count) {
		for (unsigned int j = slot; j + 1 < c->sub_count; j++)
			memcpy(c->sub_filters[j], c->sub_filters[j + 1], sizeof(c->sub_filters[j]));
		c->sub_count--;
	}

	return OVE_OK;
}

int ove_mqtt_loop(ove_mqtt_client_t client, uint64_t timeout_ns)
{
	if (!client || !client->connected)
		return OVE_ERR_INVALID_PARAM;
	return mqtt_wait_for(client, 0, 0, OVE_MQTT_QOS0, timeout_ns, NULL);
}
