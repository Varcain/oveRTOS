/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "framework/ove_test.h"
#include "ove_net_tls_internal.h"
#include <stdlib.h>
#include <string.h>

void *ove_test_mqtt_malloc(size_t size);
void ove_test_mqtt_free(void *ptr);

enum failure_stage {
	FAIL_NONE,
	FAIL_DNS,
	FAIL_OPEN,
	FAIL_CONNECT,
	FAIL_TLS_INIT,
	FAIL_HANDSHAKE,
	FAIL_SEND,
	FAIL_RECV,
	FAIL_SHORT,
	FAIL_LENGTH,
	FAIL_SESSION_PRESENT,
	FAIL_RESERVED,
	FAIL_REFUSED,
	FAIL_ZERO_SEND,
	FAIL_PARTIAL_SEND,
	FAIL_PUBACK_TIMEOUT,
	FAIL_PING_TIMEOUT
};

struct allocation {
	unsigned char *raw;
	void *data;
	size_t size;
};

struct owned_resource {
	void *storage;
	uintptr_t id;
	int active;
};

static struct {
	struct allocation blocks[64];
	struct owned_resource sockets[64];
	struct owned_resource sessions[64];
	unsigned int malloc_calls;
	unsigned int fail_malloc;
	unsigned int live_blocks;
	unsigned int io_calls;
	unsigned int send_calls;
	unsigned int recv_calls;
	uint64_t now;
	uint64_t read_cost;
	uint64_t waits[16];
	unsigned int timeout_mask;
	unsigned int early_mask;
	uint64_t early_shortfall;
	unsigned int live_sockets;
	unsigned int live_sessions;
	unsigned int bad_cleanup;
	unsigned int corrupt;
	unsigned int tls_reinit;
	unsigned int socket_reinit;
	unsigned int tls_close_calls;
	unsigned int tls_deinit_calls;
	unsigned int socket_close_calls;
	unsigned int callback_count;
	enum failure_stage failure;
	uint8_t sent[CONFIG_OVE_NET_MQTT_TX_BUF + 64];
	size_t sent_size;
	uint8_t incoming[160];
	size_t read_limit;
	size_t incoming_size;
} probe;

static char credential[65537];

int ove_time_get_ns(uint64_t *out)
{
	*out = probe.now;
	return OVE_OK;
}

void *ove_test_mqtt_malloc(size_t size)
{
	++probe.malloc_calls;
#ifdef CONFIG_OVE_ZERO_HEAP
	(void)size;
	return NULL;
#else
	if (probe.fail_malloc == probe.malloc_calls)
		return NULL;
	for (size_t i = 0; i < 64; ++i) {
		if (probe.blocks[i].raw)
			continue;
		unsigned char *raw = malloc(size + 32);
		if (!raw)
			return NULL;
		memset(raw, 0xa5, 16);
		memset(raw + 16 + size, 0xa5, 16);
		probe.blocks[i] = (struct allocation){raw, raw + 16, size};
		++probe.live_blocks;
		return raw + 16;
	}
	return NULL;
#endif
}

void ove_test_mqtt_free(void *ptr)
{
	if (!ptr)
		return;
	for (size_t i = 0; i < 64; ++i) {
		struct allocation *b = &probe.blocks[i];
		if (b->data != ptr || !b->raw)
			continue;
		for (size_t j = 0; j < 16; ++j)
			if (b->raw[j] != 0xa5 || b->raw[16 + b->size + j] != 0xa5)
				++probe.corrupt;
		free(b->raw);
		*b = (struct allocation){0};
		--probe.live_blocks;
		return;
	}
	++probe.bad_cleanup;
}

static uintptr_t resource_open(struct owned_resource *table, void *storage)
{
	uintptr_t id = 1;
	for (size_t i = 0; i < 64; ++i) {
		if (table[i].id >= id)
			id = table[i].id + 1;
	}
	for (size_t i = 0; i < 64; ++i) {
		if (!table[i].active) {
			table[i] = (struct owned_resource){storage, id, 1};
			return id;
		}
	}
	return 0;
}

static int resource_close(struct owned_resource *table, void *storage, uintptr_t id)
{
	for (size_t i = 0; i < 64; ++i) {
		if (table[i].active && table[i].storage == storage && table[i].id == id) {
			table[i].active = 0;
			return 1;
		}
	}
	++probe.bad_cleanup;
	return 0;
}

int ove_dns_resolve(const char *host, ove_sockaddr_t *addr, uint64_t timeout)
{
	(void)host;
	(void)timeout;
	++probe.io_calls;
	memset(addr, 0, sizeof(*addr));
	return probe.failure == FAIL_DNS ? OVE_ERR_NET_RESET : OVE_OK;
}

int ove_socket_open(ove_socket_t *sock, ove_socket_storage_t *storage, ove_af_t af,
		    ove_sock_type_t type)
{
	(void)af;
	(void)type;
	++probe.io_calls;
	if (probe.failure == FAIL_OPEN)
		return OVE_ERR_NET_RESET;
	for (size_t i = 0; i < 64; ++i)
		if (probe.sockets[i].active && probe.sockets[i].storage == storage)
			++probe.socket_reinit;
	storage->fd = (int)resource_open(probe.sockets, storage);
	*sock = storage;
	++probe.live_sockets;
	return OVE_OK;
}

int ove_socket_connect(ove_socket_t sock, const ove_sockaddr_t *addr, uint64_t timeout)
{
	(void)sock;
	(void)addr;
	(void)timeout;
	++probe.io_calls;
	return probe.failure == FAIL_CONNECT ? OVE_ERR_NET_RESET : OVE_OK;
}

void ove_socket_close(ove_socket_t sock)
{
	++probe.socket_close_calls;
	if (!sock) {
		++probe.bad_cleanup;
		return;
	}
	if (resource_close(probe.sockets, sock, (uintptr_t)sock->fd))
		--probe.live_sockets;
	sock->fd = -1;
}

static int scripted_send(const void *data, size_t size, size_t *sent)
{
	++probe.io_calls;
	++probe.send_calls;
	*sent = 0;
	if (probe.failure == FAIL_PING_TIMEOUT && size && *(const uint8_t *)data == 0xc0)
		return OVE_ERR_TIMEOUT;
	if (probe.failure == FAIL_PUBACK_TIMEOUT && size && *(const uint8_t *)data == 0x40)
		return OVE_ERR_TIMEOUT;
	if (probe.failure == FAIL_SEND ||
	    (probe.failure == FAIL_PARTIAL_SEND && probe.send_calls > 1))
		return OVE_ERR_NET_RESET;
	if (probe.failure == FAIL_ZERO_SEND)
		return OVE_OK;
	if (probe.failure == FAIL_PARTIAL_SEND && size > 2)
		size = 2;
	if (probe.sent_size + size <= sizeof(probe.sent))
		memcpy(probe.sent + probe.sent_size, data, size);
	else
		++probe.corrupt;
	probe.sent_size += size;
	*sent = size;
	return OVE_OK;
}

int ove_socket_send(ove_socket_t sock, const void *data, size_t size, size_t *sent)
{
	if (!sock || sock->fd < 0)
		++probe.bad_cleanup;
	return scripted_send(data, size, sent);
}

static int scripted_recv(void *data, size_t size, size_t *received)
{
	++probe.io_calls;
	++probe.recv_calls;
	*received = 0;
	if (probe.timeout_mask & 1u) {
		probe.timeout_mask >>= 1;
		return OVE_ERR_TIMEOUT;
	}
	probe.timeout_mask >>= 1;
	if (probe.failure == FAIL_RECV)
		return OVE_ERR_NET_RESET;
	assert_true(size > 0);
	if (probe.read_limit && size > probe.read_limit)
		size = probe.read_limit;
	if (probe.recv_calls > 1 || probe.incoming_size) {
		if (!probe.incoming_size)
			return OVE_ERR_TIMEOUT;
		*received = probe.incoming_size < size ? probe.incoming_size : size;
		memcpy(data, probe.incoming, *received);
		probe.incoming_size -= *received;
		memmove(probe.incoming, probe.incoming + *received, probe.incoming_size);
		return OVE_OK;
	}
	uint8_t connack[4] = {0x20, 0x02, 0, probe.failure == FAIL_REFUSED ? 5 : 0};
	if (probe.failure == FAIL_LENGTH)
		connack[1] = 1;
	if (probe.failure == FAIL_SESSION_PRESENT || probe.failure == FAIL_RESERVED)
		connack[2] = probe.failure == FAIL_SESSION_PRESENT ? 1 : 2;
	size_t count = probe.failure == FAIL_SHORT ? 3 : 4;
	*received = count < size ? count : size;
	memcpy(data, connack, *received);
	return OVE_OK;
}

int ove_socket_recv(ove_socket_t sock, void *data, size_t size, size_t *received, uint64_t timeout)
{
	if (probe.recv_calls < sizeof(probe.waits) / sizeof(probe.waits[0]))
		probe.waits[probe.recv_calls] = timeout;
	if (!sock || sock->fd < 0)
		++probe.bad_cleanup;
	int ret = scripted_recv(data, size, received);
	if (ret == OVE_ERR_TIMEOUT) {
		uint64_t step = timeout;
		if ((probe.early_mask & 1u) && step > probe.early_shortfall)
			step -= probe.early_shortfall;
		probe.early_mask >>= 1;
		probe.now += step;
	} else {
		probe.now += probe.read_cost;
	}
	return ret;
}

#ifdef CONFIG_OVE_NET_TLS
int ove_tls_init(ove_tls_t *tls, ove_tls_storage_t *storage)
{
	++probe.io_calls;
	if (probe.failure == FAIL_TLS_INIT)
		return OVE_ERR_NO_MEMORY;
	for (size_t i = 0; i < 64; ++i)
		if (probe.sessions[i].active && probe.sessions[i].storage == storage)
			++probe.tls_reinit;
	memset(storage, 0, sizeof(*storage));
	storage->ssl = (void *)resource_open(probe.sessions, storage);
	*tls = storage;
	++probe.live_sessions;
	return OVE_OK;
}

int ove_tls_handshake(ove_tls_t tls, ove_socket_t sock, const ove_tls_config_t *cfg)
{
	(void)cfg;
	++probe.io_calls;
	tls->sock = sock;
	return probe.failure == FAIL_HANDSHAKE ? OVE_ERR_NET_RESET : OVE_OK;
}

void ove_tls_close(ove_tls_t tls)
{
	if (!tls || !tls->ssl)
		++probe.bad_cleanup;
	++probe.tls_close_calls;
}

void ove_tls_deinit(ove_tls_t tls)
{
	++probe.tls_deinit_calls;
	if (!tls) {
		++probe.bad_cleanup;
		return;
	}
	if (resource_close(probe.sessions, tls, (uintptr_t)tls->ssl))
		--probe.live_sessions;
	tls->ssl = NULL;
}

int ove_tls_send(ove_tls_t tls, const void *data, size_t size, size_t *sent)
{
	if (!tls || !tls->ssl)
		++probe.bad_cleanup;
	return scripted_send(data, size, sent);
}

int ove_tls_recv_timed(ove_tls_t tls, void *data, size_t size, size_t *received, uint64_t timeout)
{
	if (!tls || !tls->ssl) {
		++probe.bad_cleanup;
		return OVE_ERR_INVALID_PARAM;
	}
	return ove_socket_recv(tls->sock, data, size, received, timeout);
}
#endif

static int setup(void **state)
{
	(void)state;
	memset(&probe, 0, sizeof(probe));
	memset(credential, 'x', sizeof(credential) - 1);
	credential[sizeof(credential) - 1] = 0;
	return 0;
}

static int teardown(void **state)
{
	(void)state;
	/* The dependency doubles own no asynchronous actors. Preserve leak/canary
	 * observations in assertions, then release any deliberately broken owner. */
	for (size_t i = 0; i < 64; ++i)
		if (probe.blocks[i].raw)
			free(probe.blocks[i].raw);
	return 0;
}

static ove_mqtt_config_t config(void)
{
	ove_mqtt_config_t cfg = {.host = "broker", .port = 1883, .client_id = "client"};
#ifdef CONFIG_OVE_NET_TLS
	cfg.use_tls = 1;
#endif
	return cfg;
}

static void assert_clean(void)
{
	assert_int_equal(probe.live_sockets, 0);
	assert_int_equal(probe.live_sessions, 0);
	assert_int_equal(probe.live_blocks, 0);
	assert_int_equal(probe.corrupt, 0);
	assert_int_equal(probe.bad_cleanup, 0);
}

static void test_long_credentials_preflight(void **state)
{
	(void)state;
	for (int field = 0; field < 3; ++field) {
		ove_mqtt_client_storage_t storage;
		ove_mqtt_client_t c = NULL;
		OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
		ove_mqtt_config_t cfg = config();
		if (field == 0)
			cfg.client_id = credential;
		if (field == 1)
			cfg.username = credential;
		if (field == 2)
			cfg.password = credential;
		int rc = ove_mqtt_connect(c, &cfg);
		unsigned int io = probe.io_calls;
		unsigned int allocations = probe.malloc_calls;
		ove_mqtt_client_deinit(c);
		assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
		assert_int_equal(io, 0);
		assert_int_equal(allocations, 0);
		assert_clean();
	}
}

static void test_connect_reuses_buffers(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	for (unsigned int i = 0; i < 5; ++i) {
		probe.recv_calls = 0;
		OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
		ove_mqtt_disconnect(c);
	}
	unsigned int allocations = probe.malloc_calls;
	ove_mqtt_client_deinit(c);
#ifdef CONFIG_OVE_ZERO_HEAP
	assert_int_equal(allocations, 0);
#else
	assert_int_equal(allocations, 2);
#endif
	assert_clean();
}

static void test_live_deinit_closes_transport(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	ove_mqtt_client_deinit(c);
	ove_mqtt_client_deinit(c);
	ove_mqtt_disconnect(c);
	assert_clean();
}

static void original_callback(const char *topic, size_t tlen, const void *payload, size_t plen,
			      void *data)
{
	if (tlen == 1 && topic[0] == 't' && plen == 1 && *(const char *)payload == 'v')
		++*(int *)data;
}

static void replacement_callback(const char *topic, size_t tlen, const void *payload, size_t plen,
				 void *data)
{
	(void)topic;
	(void)tlen;
	(void)payload;
	(void)plen;
	++*(int *)data;
}

static void test_connected_rejects_second_connect(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	int original_calls = 0, replacement_calls = 0;
	ove_mqtt_config_t cfg = config();
	cfg.on_message = original_callback;
	cfg.user_data = &original_calls;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	c->keep_alive_s = 99;
	c->pkt_id = 37;
	c->sub_count = 1;
	strcpy(c->sub_filters[0], "t");
	unsigned char snapshot[sizeof(storage)];
	memcpy(snapshot, &storage, sizeof(storage));
	unsigned int before = probe.io_calls;
	unsigned int allocated_before = probe.malloc_calls;
	unsigned int blocks_before = probe.live_blocks;
	cfg.client_id = "replacement";
	cfg.username = "new-user";
	cfg.password = "new-password";
	cfg.keep_alive_s = 11;
	cfg.on_message = replacement_callback;
	cfg.user_data = &replacement_calls;
	probe.recv_calls = 0;
	int rc = ove_mqtt_connect(c, &cfg);
	unsigned int after = probe.io_calls;
	int untouched = memcmp(snapshot, &storage, sizeof(storage)) == 0;
	int same_allocations = allocated_before == probe.malloc_calls &&
			       blocks_before == probe.live_blocks;
	int publish = ove_mqtt_publish(c, "t", "v", 1, OVE_MQTT_QOS0);
	const uint8_t packet[] = {0x30, 4, 0, 1, 't', 'v'};
	memcpy(probe.incoming, packet, sizeof(packet));
	probe.incoming_size = sizeof(packet);
	/* A rejected attempt must not restart the existing receive stream. */
	probe.recv_calls = 1;
	int loop = ove_mqtt_loop(c, OVE_MS(100));
	ove_mqtt_disconnect(c);
	ove_mqtt_client_deinit(c);
	assert_int_equal(rc, OVE_ERR_BUSY);
	assert_int_equal(after, before);
	assert_true(untouched && same_allocations);
	assert_int_equal(publish, OVE_OK);
	assert_int_equal(loop, OVE_OK);
	assert_int_equal(original_calls, 1);
	assert_int_equal(replacement_calls, 0);
	assert_int_equal(probe.tls_reinit, 0);
	assert_int_equal(probe.socket_reinit, 0);
	assert_clean();
}

static void test_disconnect_send_failure_still_releases(void **state)
{
	(void)state;
	for (int zero = 0; zero < 2; ++zero) {
		(void)setup(NULL);
		ove_mqtt_client_storage_t storage;
		ove_mqtt_client_t c = NULL;
		OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
		ove_mqtt_config_t cfg = config();
		OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
		uint8_t *rx = c->rx_buf, *tx = c->tx_buf;
		probe.failure = zero ? FAIL_ZERO_SEND : FAIL_SEND;
		ove_mqtt_disconnect(c);
		unsigned int live = probe.live_sockets + probe.live_sessions;
		int retained = rx == c->rx_buf && tx == c->tx_buf;
		unsigned int sends = probe.send_calls;
		unsigned int releases = probe.socket_close_calls + probe.tls_deinit_calls;
		ove_mqtt_disconnect(c);
		int once = sends == probe.send_calls &&
			   releases == probe.socket_close_calls + probe.tls_deinit_calls;
		probe.failure = FAIL_NONE;
		probe.recv_calls = 0;
		int retry = ove_mqtt_connect(c, &cfg);
		ove_mqtt_client_deinit(c);
		assert_int_equal(live, 0);
		assert_true(retained && once);
		assert_int_equal(retry, OVE_OK);
		assert_clean();
	}
}

static void test_frame_capacity(void **state)
{
	(void)state;
	if (CONFIG_OVE_NET_MQTT_TX_BUF != 512 && CONFIG_OVE_NET_MQTT_TX_BUF != 130)
		skip();
	size_t length = CONFIG_OVE_NET_MQTT_TX_BUF == 512 ? 497 : 115;
	credential[length] = 0;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.client_id = credential;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	size_t sent = probe.sent_size;
	ove_mqtt_disconnect(c);
	credential[length] = 'x';
	credential[length + 1] = 0;
	unsigned int before = probe.io_calls;
	int rc = ove_mqtt_connect(c, &cfg);
	unsigned int after = probe.io_calls;
	ove_mqtt_client_deinit(c);
	assert_int_equal(sent, CONFIG_OVE_NET_MQTT_TX_BUF == 512 ? 512 : 129);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
	assert_int_equal(after, before);
	assert_clean();
}

static void test_optional_field_capacity(void **state)
{
	(void)state;
	if (CONFIG_OVE_NET_MQTT_TX_BUF != 512)
		skip();
	credential[170] = 0;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.client_id = cfg.username = cfg.password = credential;
	int rc = ove_mqtt_connect(c, &cfg);
	unsigned int effects = probe.io_calls + probe.malloc_calls;
	ove_mqtt_client_deinit(c);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
	assert_int_equal(effects, 0);
	assert_clean();
}

static void test_empty_optional_fields(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.username = cfg.password = "";
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	unsigned int flags = probe.sent[9];
	size_t size = probe.sent_size;
	ove_mqtt_disconnect(c);
	ove_mqtt_client_deinit(c);
	assert_int_equal(flags, 0xc2);
	assert_int_equal(size, 24);
	assert_clean();
}

static void test_empty_optional_prefix_counts(void **state)
{
	(void)state;
	if (CONFIG_OVE_NET_MQTT_TX_BUF != 512)
		skip();
	credential[497] = 0;
	for (int field = 0; field < 2; ++field) {
		ove_mqtt_client_storage_t storage;
		ove_mqtt_client_t c = NULL;
		OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
		ove_mqtt_config_t cfg = config();
		cfg.client_id = credential;
		if (field == 0)
			cfg.username = "";
		else
			cfg.password = "";
		int rc = ove_mqtt_connect(c, &cfg);
		unsigned int effects = probe.io_calls + probe.malloc_calls;
		ove_mqtt_client_deinit(c);
		assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
		assert_int_equal(effects, 0);
		assert_clean();
	}
}

static void test_wire_length_boundary(void **state)
{
	(void)state;
	if (CONFIG_OVE_NET_MQTT_TX_BUF < 196625)
		skip();
	for (int field = 0; field < 4; ++field) {
		(void)setup(NULL);
		credential[65535] = 0;
		ove_mqtt_client_storage_t storage;
		ove_mqtt_client_t c = NULL;
		OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
		ove_mqtt_config_t cfg = config();
		if (field == 0)
			cfg.client_id = credential;
		if (field == 1)
			cfg.username = credential;
		if (field == 2) {
			cfg.username = "";
			cfg.password = credential;
		}
		if (field == 3)
			cfg.client_id = cfg.username = cfg.password = credential;
		int rc = ove_mqtt_connect(c, &cfg);
		size_t prefix = field == 1 ? 22 : field == 2 ? 24 : 14;
		int exact_prefix = probe.sent[prefix] == 0xff && probe.sent[prefix + 1] == 0xff;
		size_t total = probe.sent_size;
		ove_mqtt_disconnect(c);
		ove_mqtt_client_deinit(c);
		assert_int_equal(rc, OVE_OK);
		assert_true(exact_prefix);
		if (field == 3)
			assert_int_equal(total, 196625);
		assert_clean();
	}
}

static void test_small_rx_preflight(void **state)
{
	(void)state;
	if (CONFIG_OVE_NET_MQTT_RX_BUF >= 4)
		skip();
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	int rc = ove_mqtt_connect(c, &cfg);
	unsigned int effects = probe.io_calls + probe.malloc_calls;
	ove_mqtt_client_deinit(c);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
	assert_int_equal(effects, 0);
	assert_clean();
}

static void test_unavailable_tls_preflight(void **state)
{
	(void)state;
#ifdef CONFIG_OVE_NET_TLS
	skip();
#else
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.use_tls = 1;
	int rc = ove_mqtt_connect(c, &cfg);
	unsigned int effects = probe.io_calls + probe.malloc_calls;
	ove_mqtt_client_deinit(c);
	assert_int_equal(rc, OVE_ERR_NOT_SUPPORTED);
	assert_int_equal(effects, 0);
	assert_clean();
#endif
}

static void test_partial_buffer_allocation(void **state)
{
	(void)state;
#ifdef CONFIG_OVE_ZERO_HEAP
	skip();
#else
	for (unsigned int fail = 1; fail <= 2; ++fail) {
		(void)setup(NULL);
		ove_mqtt_client_storage_t storage;
		ove_mqtt_client_t c = NULL;
		OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
		ove_mqtt_config_t cfg = config();
		probe.fail_malloc = fail;
		int rc = ove_mqtt_connect(c, &cfg);
		unsigned int live = probe.live_blocks;
		int unpublished = c->rx_buf == NULL && c->tx_buf == NULL;
		unsigned int io = probe.io_calls;
		probe.fail_malloc = 0;
		int retry = ove_mqtt_connect(c, &cfg);
		ove_mqtt_disconnect(c);
		ove_mqtt_client_deinit(c);
		assert_int_equal(rc, OVE_ERR_NO_MEMORY);
		assert_int_equal(live, 0);
		assert_true(unpublished);
		assert_int_equal(io, 0);
		assert_int_equal(retry, OVE_OK);
		assert_clean();
	}
#endif
}

static void test_failure_stage_recovery(void **state)
{
	(void)state;
	for (enum failure_stage stage = FAIL_DNS; stage <= FAIL_PARTIAL_SEND; ++stage) {
#ifndef CONFIG_OVE_NET_TLS
		if (stage == FAIL_TLS_INIT || stage == FAIL_HANDSHAKE)
			continue;
#endif
		(void)setup(NULL);
		ove_mqtt_client_storage_t storage;
		ove_mqtt_client_t c = NULL;
		OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
		ove_mqtt_config_t cfg = config();
		probe.failure = stage;
		int rc = ove_mqtt_connect(c, &cfg);
		unsigned int sockets = probe.live_sockets, sessions = probe.live_sessions;
		int handles_cleared = c->sock == NULL && c->tls == NULL;
		uint8_t *rx = c->rx_buf, *tx = c->tx_buf;
		probe.failure = FAIL_NONE;
		probe.recv_calls = 0;
		int retry = ove_mqtt_connect(c, &cfg);
		int reused = rx == c->rx_buf && tx == c->tx_buf;
		ove_mqtt_disconnect(c);
		ove_mqtt_client_deinit(c);
		int expected = stage == FAIL_TLS_INIT	 ? OVE_ERR_NO_MEMORY
			       : stage == FAIL_ZERO_SEND ? OVE_ERR_NET_CLOSED
			       : stage >= FAIL_SHORT && stage <= FAIL_REFUSED
				       ? OVE_ERR_NOT_SUPPORTED
				       : OVE_ERR_NET_RESET;
		assert_int_equal(rc, expected);
		assert_int_equal(sockets + sessions, 0);
		assert_true(handles_cleared && reused);
		assert_int_equal(retry, OVE_OK);
		assert_clean();
	}
}

static ove_mqtt_client_t connected_client(ove_mqtt_client_storage_t *storage)
{
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, storage));
	ove_mqtt_config_t cfg = config();
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	return c;
}

static void reply(const uint8_t *bytes, size_t count)
{
	assert_true(count <= sizeof(probe.incoming));
	probe.sent_size = 0;
	memcpy(probe.incoming, bytes, count);
	probe.incoming_size = count;
}

static ove_mqtt_client_t plain_client(ove_mqtt_client_storage_t *storage)
{
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, storage));
	ove_mqtt_config_t cfg = config();
	cfg.use_tls = 0;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	return c;
}

static void test_keepalive_idle(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	uint64_t base = (1ULL << 32) - OVE_SEC(1);
	probe.now = base;
	probe.read_cost = OVE_SEC(1);
	ove_mqtt_client_t c = connected_client(&storage);
	assert_int_equal(c->last_tx_ns_hi, 0);
	assert_int_equal(c->last_tx_ns_lo, (uint32_t)base);
	probe.sent_size = 0;
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, 0));
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(50)));
	assert_int_equal(probe.sent_size, 0);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_WAIT_FOREVER));
	assert_int_equal(probe.waits[3], OVE_MS(58950));
	assert_int_equal(probe.now, base + OVE_SEC(60));
	assert_int_equal(c->last_tx_ns_hi, (uint32_t)((base + OVE_SEC(60)) >> 32));
	assert_int_equal(c->last_tx_ns_lo, (uint32_t)(base + OVE_SEC(60)));
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_SEC(90)));
	assert_int_equal(probe.waits[4], OVE_SEC(60));
	assert_int_equal(probe.now, base + OVE_SEC(120));
	assert_int_equal(probe.sent_size, 4);
	assert_memory_equal(probe.sent, ((uint8_t[]){0xc0, 0, 0xc0, 0}), 4);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_keepalive_traffic(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	probe.now = OVE_SEC(30);
	OVE_TEST_ASSERT_OK(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS0));
	reply((uint8_t[]){0x30, 3, 0, 1, 't', 0x30, 3, 0, 1, 't'}, 10);
	probe.read_limit = 5;
	probe.read_cost = OVE_SEC(30);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_WAIT_FOREVER));
	assert_int_equal(probe.waits[1], OVE_SEC(60));
	assert_int_equal(probe.sent_size, 0);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_WAIT_FOREVER));
	assert_int_equal(probe.waits[2], OVE_SEC(30));
	assert_int_equal(probe.sent_size, 2);
	assert_memory_equal(probe.sent, ((uint8_t[]){0xc0, 0}), 2);
	probe.read_limit = 0;
	reply((uint8_t[]){0x32, 5, 0, 1, 't', 0, 1}, 7);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_WAIT_FOREVER));
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_WAIT_FOREVER));
	assert_int_equal(probe.waits[4], OVE_SEC(60));
	assert_memory_equal(probe.sent, ((uint8_t[]){0x40, 2, 0, 1, 0xc0, 0}), 6);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_keepalive_failure(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	probe.now = OVE_SEC(60);
	probe.failure = FAIL_PING_TIMEOUT;
	assert_int_equal(ove_mqtt_loop(c, 0), OVE_ERR_TIMEOUT);
	assert_true(!c->connected && !c->sock && !c->tls);
	probe.recv_calls = 0;
	probe.failure = FAIL_NONE;
	ove_mqtt_config_t cfg = config();
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	probe.failure = FAIL_SEND;
	assert_int_equal(ove_mqtt_loop(c, OVE_SEC(90)), OVE_ERR_NET_RESET);
	assert_int_equal(probe.waits[1], OVE_SEC(60));
	assert_true(!c->connected && !c->sock && !c->tls);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_keepalive_suback(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.keep_alive_s = 2;
	int calls = 0;
	cfg.on_message = original_callback;
	cfg.user_data = &calls;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	reply((uint8_t[]){0xd0, 0, 0xd0, 0, 0x30, 4, 0, 1, 't', 'v', 0x90, 3, 0, 1, 0}, 15);
	probe.timeout_mask = 5; /* First and third receives time out before PINGRESP. */
	probe.read_limit = 2;
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0));
	assert_int_equal(probe.waits[1], OVE_SEC(2));
	assert_int_equal(probe.waits[3], OVE_SEC(2));
	assert_int_equal(probe.waits[5], OVE_SEC(1));
	assert_int_equal(probe.sent_size, 12);
	assert_memory_equal(probe.sent + 8, ((uint8_t[]){0xc0, 0, 0xc0, 0}), 4);
	assert_int_equal(calls, 1);
	assert_string_equal(c->sub_filters[0], "t");
	unsigned int before = probe.recv_calls;
	assert_int_equal(ove_mqtt_subscribe(c, "s", OVE_MQTT_QOS0), OVE_ERR_TIMEOUT);
	assert_int_equal(probe.recv_calls, before + 3);
	assert_int_equal(probe.waits[before + 2], OVE_SEC(1));
	assert_int_equal(probe.sent_size, 24);
	assert_memory_equal(probe.sent + 20, ((uint8_t[]){0xc0, 0, 0xc0, 0}), 4);
	assert_int_equal(probe.now, OVE_SEC(9));
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void disconnected_callback(const char *topic, size_t tlen, const void *payload, size_t plen,
				  void *data);

static void test_keepalive_edges(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.keep_alive_s = 2;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	probe.sent_size = 0;
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_SEC(2)));
	assert_int_equal(probe.recv_calls, 2);
	assert_int_equal(probe.waits[1], OVE_SEC(2));
	assert_int_equal(probe.now, OVE_SEC(2));
	assert_int_equal(probe.sent_size, 2);
	assert_memory_equal(probe.sent, ((uint8_t[]){0xc0, 0}), 2);
	probe.sent_size = 0;
	assert_int_equal(ove_mqtt_unsubscribe(c, "t"), OVE_ERR_TIMEOUT);
	assert_int_equal(probe.recv_calls, 3);
	assert_int_equal(probe.waits[2], OVE_SEC(2));
	assert_int_equal(probe.now, OVE_SEC(4));
	assert_int_equal(probe.sent_size, 9);
	assert_memory_equal(probe.sent + 7, ((uint8_t[]){0xc0, 0}), 2);
	int calls = 0;
	c->on_message = original_callback;
	c->user_data = &calls;
	reply((uint8_t[]){0x40, 2, 0, 2, 0x30, 4, 0, 1, 't', 'v'}, 10);
	OVE_TEST_ASSERT_OK(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1));
	probe.now += OVE_SEC(2);
	probe.sent_size = 0;
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_SEC(10)));
	assert_int_equal(calls, 1);
	assert_int_equal(probe.recv_calls, 4);
	assert_int_equal(probe.sent_size, 2);
	assert_memory_equal(probe.sent, ((uint8_t[]){0xc0, 0}), 2);
	c->on_message = disconnected_callback;
	c->user_data = c;
	probe.callback_count = 0;
	probe.read_cost = OVE_SEC(2);
	reply((uint8_t[]){0x30, 4, 0, 1, 't', 'v'}, 6);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_WAIT_FOREVER));
	assert_int_equal(probe.callback_count, 1);
	assert_int_equal(probe.recv_calls, 5);
	assert_int_equal(probe.sent_size, 2);
	assert_memory_equal(probe.sent, ((uint8_t[]){0xe0, 0}), 2);
	assert_true(!c->connected && !c->sock && !c->tls);
	probe.recv_calls = 0;
	probe.read_cost = 0;
	cfg.on_message = disconnected_callback;
	cfg.user_data = c;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	probe.callback_count = 0;
	probe.read_cost = OVE_SEC(2);
	reply((uint8_t[]){0x30, 4, 0, 1, 't', 'v', 0x90, 3, 0, 1, 0}, 11);
	assert_int_equal(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0), OVE_ERR_NET_CLOSED);
	assert_int_equal(probe.callback_count, 1);
	assert_int_equal(probe.recv_calls, 2);
	assert_int_equal(probe.sent_size, 10);
	assert_memory_equal(probe.sent + 8, ((uint8_t[]){0xe0, 0}), 2);
	assert_true(!c->connected && !c->sock && !c->tls && !c->sub_count);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_keepalive_early_wake(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.keep_alive_s = 2;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	reply((uint8_t[]){0x90, 3, 0, 1, 0}, 5);
	probe.timeout_mask = 3;
	probe.early_mask = 1;
	probe.early_shortfall = OVE_US(500);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0));
	assert_int_equal(probe.recv_calls, 4);
	assert_int_equal(probe.waits[1], OVE_SEC(2));
	assert_int_equal(probe.waits[2], OVE_US(500));
	assert_int_equal(probe.waits[3], OVE_SEC(2));
	assert_int_equal(probe.now, OVE_SEC(2));
	assert_int_equal(probe.sent_size, 10);
	assert_memory_equal(probe.sent + 8, ((uint8_t[]){0xc0, 0}), 2);
	assert_string_equal(c->sub_filters[0], "t");
	probe.sent_size = 0;
	probe.early_mask = 1;
	probe.early_shortfall = OVE_US(500);
	assert_int_equal(ove_mqtt_subscribe(c, "s", OVE_MQTT_QOS0), OVE_ERR_TIMEOUT);
	assert_int_equal(probe.recv_calls, 8);
	assert_int_equal(probe.waits[4], OVE_SEC(2));
	assert_int_equal(probe.waits[5], OVE_US(500));
	assert_int_equal(probe.waits[6], OVE_SEC(2));
	assert_int_equal(probe.waits[7], OVE_SEC(1));
	assert_int_equal(probe.now, OVE_SEC(7));
	assert_int_equal(probe.sent_size, 12);
	assert_memory_equal(probe.sent + 8, ((uint8_t[]){0xc0, 0, 0xc0, 0}), 4);
	assert_int_equal(c->sub_count, 1);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_connack_budget(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	probe.read_limit = 2;
	probe.read_cost = OVE_MS(3000);
	reply((uint8_t[]){0x20, 2, 0, 0}, 4);
	ove_mqtt_client_t c = plain_client(&storage);
	assert_int_equal(probe.waits[0], OVE_MS(10000));
	assert_int_equal(probe.waits[1], OVE_MS(7000));
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_puback_budget(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = plain_client(&storage);
	probe.read_limit = 2;
	probe.read_cost = OVE_MS(1000);
	reply((uint8_t[]){0xd0, 0, 0x40, 2, 0, 1}, 6);
	OVE_TEST_ASSERT_OK(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1));
	assert_int_equal(probe.waits[1], OVE_MS(5000));
	assert_int_equal(probe.waits[2], OVE_MS(4000));
	assert_int_equal(probe.waits[3], OVE_MS(3000));
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_unsuback_budget_exhausted(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = plain_client(&storage);
	probe.read_limit = 2;
	probe.read_cost = OVE_MS(2000);
	reply((uint8_t[]){0xb0, 2, 0, 1}, 4);
	assert_int_equal(ove_mqtt_unsubscribe(c, "t"), OVE_ERR_TIMEOUT);
	assert_int_equal(probe.recv_calls, 2);
	assert_int_equal(c->rx_used, 2);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_silent_suback(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = plain_client(&storage);
	probe.read_cost = OVE_MS(5000);
	assert_int_equal(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0), OVE_ERR_TIMEOUT);
	assert_int_equal(probe.waits[1], OVE_MS(5000));
	assert_int_equal(probe.recv_calls, 2);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_many_unrelated_acks(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = plain_client(&storage);
	probe.read_limit = 4;
	probe.read_cost = OVE_MS(10);
	uint8_t packets[12 * 4];
	for (size_t i = 0; i < sizeof(packets); i += 4)
		memcpy(packets + i, (uint8_t[]){0x40, 2, 0, 2}, 4);
	packets[sizeof(packets) - 1] = 1;
	reply(packets, sizeof(packets));
	OVE_TEST_ASSERT_OK(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1));
	assert_int_equal(probe.waits[12], OVE_MS(4890));
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_split_connack(void **state)
{
	(void)state;
	for (size_t split = 1; split < 4; ++split) {
		(void)setup(NULL);
		ove_mqtt_client_storage_t storage;
		probe.read_limit = split;
		reply((uint8_t[]){0x20, 2, 0, 0}, 4);
		ove_mqtt_client_t c = connected_client(&storage);
		ove_mqtt_client_deinit(c);
		assert_clean();
	}
}

static void test_split_acks(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	c->pkt_id = 0x1234;
	probe.read_limit = 1;
	reply((uint8_t[]){0x30, 9, 0, 1, 't', 1, 2, 3, 4, 5, 6, 0x40, 2, 0x12, 0x34}, 15);
	OVE_TEST_ASSERT_OK(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1));
	const uint8_t packet[] = {0x32, 5, 0, 1, 't', 0x12, 0x34};
	assert_int_equal(probe.sent_size, sizeof(packet));
	assert_memory_equal(probe.sent, packet, sizeof(packet));
	reply((uint8_t[]){0x90, 3, 0x12, 0x35, 0}, 5);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0));
	reply((uint8_t[]){0xb0, 2, 0x12, 0x36}, 4);
	OVE_TEST_ASSERT_OK(ove_mqtt_unsubscribe(c, "t"));
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_ack_tail(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	int calls = 0;
	c->on_message = original_callback;
	c->user_data = &calls;
	reply((uint8_t[]){0x40, 2, 0, 1, 0x30, 4, 0, 1, 't', 'v', 0x40, 2}, 12);
	OVE_TEST_ASSERT_OK(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1));
	unsigned int reads = probe.recv_calls;
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
	assert_int_equal(calls, 1);
	assert_int_equal(probe.recv_calls, reads);
	reply((uint8_t[]){0, 2, 0x30, 4, 0}, 5);
	assert_int_equal(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1), OVE_ERR_TIMEOUT);
	reply((uint8_t[]){1, 't', 'v'}, 3);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
	assert_int_equal(calls, 2);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_loop_stream(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	int calls = 0;
	c->on_message = replacement_callback;
	c->user_data = &calls;
	c->rx_size = 131;
	reply((uint8_t[]){0xd0, 0, 0x30, 3, 0, 1, 't', 0x30, 3, 0, 1, 's', 0x30, 0x80}, 14);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
	assert_int_equal(calls, 2);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
	reply((uint8_t[129]){1, 0, 1, 't'}, 129);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
	assert_int_equal(calls, 3);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_bad_framing(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	ove_mqtt_config_t cfg = config();
	for (int malformed = 0; malformed < 2; ++malformed) {
		if (malformed)
			reply((uint8_t[]){0x30, 0x80, 0x80, 0x80, 0x80}, 5);
		else
			reply((uint8_t[]){0x30, 0x80, 8}, 3);
		assert_int_equal(ove_mqtt_loop(c, OVE_MS(1)), OVE_ERR_NOT_SUPPORTED);
		assert_int_equal(probe.live_sockets + probe.live_sessions, 0);
		probe.recv_calls = 0;
		OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	}
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_stale_acks(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	c->pkt_id = 0x101;
	reply((uint8_t[]){0x40, 2, 0, 1}, 4);
	int pub = ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1);
	reply((uint8_t[]){0x90, 3, 1, 1, 0}, 5);
	int sub = ove_mqtt_subscribe(c, "other", OVE_MQTT_QOS0);
	assert_int_equal(c->sub_count, 0);
	reply((uint8_t[]){0x90, 3, 1, 2, 0x80, 0x90, 3, 1, 3, 1}, 10);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS1));
	reply((uint8_t[]){0xb0, 2, 1, 3}, 4);
	int unsub = ove_mqtt_unsubscribe(c, "t");
	assert_int_equal(c->sub_count, 1);
	assert_int_equal(pub, OVE_ERR_TIMEOUT);
	assert_int_equal(sub, OVE_ERR_TIMEOUT);
	assert_int_equal(unsub, OVE_ERR_TIMEOUT);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_invalid_acks(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	reply((uint8_t[]){0x41, 2, 0, 1}, 4);
	assert_int_equal(ove_mqtt_publish(c, "t", NULL, 0, OVE_MQTT_QOS1), OVE_ERR_NOT_SUPPORTED);
	reply((uint8_t[]){0xb0, 0}, 2);
	assert_int_equal(ove_mqtt_unsubscribe(c, "t"), OVE_ERR_NOT_SUPPORTED);
	reply((uint8_t[]){0x90, 3, 0, 0, 0}, 5);
	assert_int_equal(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0), OVE_ERR_NOT_SUPPORTED);
	reply((uint8_t[]){0x90, 2, 0, 4}, 4);
	assert_int_equal(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0), OVE_ERR_NOT_SUPPORTED);
	assert_int_equal(c->sub_count, 0);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_subscription_grants(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	c->pkt_id = UINT16_MAX;
	credential[64] = 0;
	const char *filter = credential + 1;
	reply((uint8_t[]){0x90, 3, 255, 255, 0}, 5);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, filter, OVE_MQTT_QOS1));
	assert_int_equal(c->pkt_id, 1);
	assert_string_equal(c->sub_filters[0], filter);
	reply((uint8_t[]){0x90, 3, 0, 1, 1}, 5);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, filter, OVE_MQTT_QOS1));
	assert_int_equal(c->sub_count, 1);
	reply((uint8_t[]){0x90, 3, 0, 1, 0, 0x90, 3, 0, 2, 0x80}, 10);
	assert_int_equal(ove_mqtt_subscribe(c, filter, OVE_MQTT_QOS0), OVE_ERR_NOT_SUPPORTED);
	for (uint8_t grant = 1; grant <= 2; ++grant) {
		reply((uint8_t[]){0x90, 3, 0, 2 + grant, grant}, 5);
		assert_int_equal(ove_mqtt_subscribe(c, "other", OVE_MQTT_QOS0),
				 OVE_ERR_NOT_SUPPORTED);
	}
	assert_int_equal(c->sub_count, 1);
	assert_string_equal(c->sub_filters[0], filter);
	reply((uint8_t[]){0xb0, 2, 0, 5}, 4);
	assert_int_equal(ove_mqtt_unsubscribe(c, credential), OVE_ERR_INVALID_PARAM);
	assert_int_equal(c->sub_count, 1);
	OVE_TEST_ASSERT_OK(ove_mqtt_unsubscribe(c, filter));
	assert_int_equal(c->sub_count, 0);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_operation_preflight(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	unsigned int before = probe.io_calls;
	credential[64] = 0;
	assert_int_equal(ove_mqtt_publish(c, "", NULL, 0, OVE_MQTT_QOS0), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_mqtt_publish(c, "t", NULL, 0, 2), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_mqtt_publish(c, "t", NULL, 1, OVE_MQTT_QOS1), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_mqtt_subscribe(c, "t", 2), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_mqtt_subscribe(c, credential, OVE_MQTT_QOS0), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_mqtt_subscribe(c, "", OVE_MQTT_QOS0), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_mqtt_unsubscribe(c, ""), OVE_ERR_INVALID_PARAM);
	c->rx_size = 4;
	assert_int_equal(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0), OVE_ERR_INVALID_PARAM);
	assert_int_equal(probe.io_calls, before);
	assert_int_equal(c->pkt_id, 1);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_filter_capacity(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	for (unsigned int i = 0; i < CONFIG_OVE_NET_MQTT_MAX_SUBS; ++i)
		c->sub_filters[i][0] = 'a' + i;
	c->sub_count = CONFIG_OVE_NET_MQTT_MAX_SUBS;
	unsigned int before = probe.io_calls;
	assert_int_equal(ove_mqtt_subscribe(c, "new", OVE_MQTT_QOS0), OVE_ERR_NO_SPACE);
	assert_int_equal(probe.io_calls, before);
	assert_int_equal(c->pkt_id, 1);
	reply((uint8_t[]){0x90, 3, 0, 1, 0}, 5);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, "a", OVE_MQTT_QOS0));
	assert_true(probe.sent_size > 0 && !probe.incoming_size);
	assert_int_equal(c->sub_count, CONFIG_OVE_NET_MQTT_MAX_SUBS);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void change_filter(const char *topic, size_t tlen, const void *payload, size_t plen,
			  void *data)
{
	(void)topic;
	(void)tlen;
	(void)payload;
	(void)plen;
	*(char *)data = 'x';
}

static void test_filter_changed_in_callback(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	char filter[] = "t";
	c->on_message = change_filter;
	c->user_data = filter;
	reply((uint8_t[]){0x30, 4, 0, 1, 't', 'v', 0x90, 3, 0, 1, 0}, 11);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, filter, OVE_MQTT_QOS0));
	assert_string_equal(filter, "x");
	assert_string_equal(c->sub_filters[0], "t");
	filter[0] = 't';
	reply((uint8_t[]){0x30, 4, 0, 1, 't', 'v', 0xb0, 2, 0, 2}, 10);
	OVE_TEST_ASSERT_OK(ove_mqtt_unsubscribe(c, filter));
	assert_string_equal(filter, "x");
	assert_int_equal(c->sub_count, 0);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void early_message(const char *topic, size_t tlen, const void *payload, size_t plen,
			  void *data)
{
	ove_mqtt_client_t c = data;
	assert_int_equal(c->sub_count, 1);
	assert_int_equal(tlen, 1);
	assert_int_equal(topic[0], probe.callback_count ? 't' : 'a');
	assert_int_equal(plen, 1);
	assert_int_equal(*(const char *)payload, 'v');
	credential[0] = 'x';
	++probe.callback_count;
}

static void test_pending_filter(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	reply((uint8_t[]){0x90, 3, 0, 1, 0, 0x30, 4, 0, 1, 's', 'v'}, 11);
	OVE_TEST_ASSERT_OK(ove_mqtt_subscribe(c, "a", OVE_MQTT_QOS0));
	c->on_message = early_message;
	c->user_data = c;
	for (int grant = 0; grant <= 1; ++grant) {
		probe.callback_count = 0;
		strcpy(credential, "+");
		const uint8_t packets[] = {
			0x30, 4,    0,	  1,   'a',  'v',  0x30, 6,	    0,
			3,    'a',  '/',  'b', 'v',  0x32, 6,	 0,	    1,
			't',  0x12, 0x34, 'v', 0x90, 3,	   0,	 2 + grant, grant ? 1 : 0x80,
		};
		reply(packets, sizeof(packets));
		int rc = ove_mqtt_subscribe(c, credential, OVE_MQTT_QOS1);
		assert_int_equal(rc, grant ? OVE_OK : OVE_ERR_NOT_SUPPORTED);
		assert_int_equal(probe.callback_count, 2);
		assert_int_equal(probe.sent_size, 12);
		assert_memory_equal(probe.sent + 8, ((uint8_t[]){0x40, 2, 0x12, 0x34}), 4);
		assert_int_equal(c->sub_count, 1 + grant);
		if (!grant) {
			reply((uint8_t[]){0x30, 4, 0, 1, 't', 'v'}, 6);
			OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
			assert_int_equal(probe.callback_count, 2);
		}
	}
	assert_string_equal(c->sub_filters[1], "+");
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static const uint8_t inbound_qos1[] = {0x32, 6, 0, 1, 't', 0x12, 0x34, 'v'};

static void test_puback_without_delivery(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	int calls = 0;
	for (int filtered = 0; filtered <= 1; ++filtered) {
		if (filtered) {
			c->sub_count = 1;
			strcpy(c->sub_filters[0], "a");
			c->on_message = original_callback;
			c->user_data = &calls;
		}
		reply(inbound_qos1, sizeof(inbound_qos1));
		OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
		assert_int_equal(probe.sent_size, 4);
		assert_memory_equal(probe.sent, ((uint8_t[]){0x40, 2, 0x12, 0x34}), 4);
		assert_int_equal(c->pkt_id, 1);
		assert_int_equal(calls, 0);
	}
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void assert_inbound_failure(ove_mqtt_client_t c, int status, size_t sent)
{
	int calls = 0;
	c->on_message = original_callback;
	c->user_data = &calls;
	probe.send_calls = 0;
	assert_int_equal(ove_mqtt_loop(c, OVE_MS(1)), status);
	assert_int_equal(calls, 0);
	assert_int_equal(probe.sent_size, sent);
	assert_true(!c->connected && !c->sock && !c->tls && !c->rx_used);
	probe.failure = FAIL_NONE;
	probe.recv_calls = 0;
	ove_mqtt_config_t cfg = config();
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
}

static void test_puback_send_failure(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	reply(inbound_qos1, sizeof(inbound_qos1));
	probe.failure = FAIL_PARTIAL_SEND;
	assert_inbound_failure(c, OVE_ERR_NET_RESET, 2);
	reply(inbound_qos1, sizeof(inbound_qos1));
	probe.failure = FAIL_ZERO_SEND;
	assert_inbound_failure(c, OVE_ERR_NET_CLOSED, 0);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_puback_timeout(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	reply(inbound_qos1, sizeof(inbound_qos1));
	probe.failure = FAIL_PUBACK_TIMEOUT;
	assert_inbound_failure(c, OVE_ERR_TIMEOUT, 0);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_puback_failure_during_subscribe(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	int calls = 0;
	c->on_message = original_callback;
	c->user_data = &calls;
	reply((uint8_t[]){0x32, 6, 0, 1, 't', 0x12, 0x34, 'v', 0x90, 3, 0, 1, 1}, 13);
	probe.failure = FAIL_PUBACK_TIMEOUT;
	assert_int_equal(ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS1), OVE_ERR_TIMEOUT);
	assert_int_equal(probe.sent_size, 8);
	assert_int_equal(calls, 0);
	assert_true(!c->connected && !c->sub_count && !c->rx_used);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_invalid_publish(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = connected_client(&storage);
	const uint8_t packets[][8] = {
		{0x32, 6, 0, 1, 't', 0, 0, 'v'},
		{0x34, 6, 0, 1, 't', 0, 1, 'v'},
		{0x36, 6, 0, 1, 't', 0, 1, 'v'},
		{0x32, 4, 0, 1, 't', 0},
		{0x30, 2, 0, 0},
		{0x30, 2, 0, 1},
		{0x30, 1, 0},
	};
	for (size_t i = 0; i < sizeof(packets) / sizeof(packets[0]); ++i) {
		reply(packets[i], 2 + packets[i][1]);
		assert_inbound_failure(c, OVE_ERR_NOT_SUPPORTED, 0);
	}
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_fresh_session_clears_filters(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	c->sub_count = 1;
	strcpy(c->sub_filters[0], "old");
	ove_mqtt_disconnect(c);
	probe.recv_calls = 0;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	unsigned int filters = c->sub_count;
	ove_mqtt_disconnect(c);
	ove_mqtt_client_deinit(c);
	assert_int_equal(filters, 0);
	assert_clean();
}

static void disconnected_callback(const char *topic, size_t tlen, const void *payload, size_t plen,
				  void *data)
{
	ove_mqtt_client_t c = data;
	int before = tlen == 1 && topic[0] == 't' && plen == 1 && *(const char *)payload == 'v';
	ove_mqtt_disconnect(c);
	int after = topic[0] == 't' && *(const char *)payload == 'v';
	probe.callback_count += before && after ? 1 : 100;
}

static void test_callback_disconnect_keeps_packet(void **state)
{
	(void)state;
	ove_mqtt_client_storage_t storage;
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_init(&c, &storage));
	ove_mqtt_config_t cfg = config();
	cfg.on_message = disconnected_callback;
	cfg.user_data = c;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	const uint8_t packets[] = {0x30, 4, 0, 1, 't', 'v', 0x90, 3, 0, 1, 0};
	memcpy(probe.incoming, packets, sizeof(packets));
	probe.incoming_size = sizeof(packets);
	int rc = ove_mqtt_subscribe(c, "t", OVE_MQTT_QOS0);
	assert_int_equal(rc, OVE_ERR_NET_CLOSED);
	assert_int_equal(probe.callback_count, 1);
	probe.recv_calls = 0;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	reply((uint8_t[]){0xd0, 0, 0x32, 6, 0, 1, 't', 0x12, 0x34, 'v', 0x30, 4, 0, 1, 't', 'v'},
	      16);
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
	assert_int_equal(probe.callback_count, 2);
	assert_int_equal(probe.sent_size, 6);
	assert_memory_equal(probe.sent, ((uint8_t[]){0x40, 2, 0x12, 0x34, 0xe0, 0}), 6);
	probe.recv_calls = 0;
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	OVE_TEST_ASSERT_OK(ove_mqtt_loop(c, OVE_MS(1)));
	assert_int_equal(probe.callback_count, 2);
	ove_mqtt_client_deinit(c);
	assert_clean();
}

static void test_destroy_owns_live_transport(void **state)
{
	(void)state;
#ifdef CONFIG_OVE_ZERO_HEAP
	skip();
#else
	ove_mqtt_client_t c = NULL;
	OVE_TEST_ASSERT_OK(ove_mqtt_client_create(&c));
	ove_mqtt_config_t cfg = config();
	OVE_TEST_ASSERT_OK(ove_mqtt_connect(c, &cfg));
	ove_mqtt_client_destroy(c);
	ove_mqtt_client_destroy(NULL);
	assert_clean();
#endif
}

int main(int argc, char **argv)
{
	if (argc > 1)
		cmocka_set_test_filter(argv[1]);
	else if (CONFIG_OVE_NET_MQTT_RX_BUF < 4)
		cmocka_set_test_filter("test_small_rx_preflight");
	const struct CMUnitTest tests[] = {
		cmocka_unit_test_setup_teardown(test_long_credentials_preflight, setup, teardown),
		cmocka_unit_test_setup_teardown(test_connect_reuses_buffers, setup, teardown),
		cmocka_unit_test_setup_teardown(test_live_deinit_closes_transport, setup, teardown),
		cmocka_unit_test_setup_teardown(test_connected_rejects_second_connect, setup,
						teardown),
		cmocka_unit_test_setup_teardown(test_frame_capacity, setup, teardown),
		cmocka_unit_test_setup_teardown(test_optional_field_capacity, setup, teardown),
		cmocka_unit_test_setup_teardown(test_empty_optional_fields, setup, teardown),
		cmocka_unit_test_setup_teardown(test_empty_optional_prefix_counts, setup, teardown),
		cmocka_unit_test_setup_teardown(test_wire_length_boundary, setup, teardown),
		cmocka_unit_test_setup_teardown(test_small_rx_preflight, setup, teardown),
		cmocka_unit_test_setup_teardown(test_unavailable_tls_preflight, setup, teardown),
		cmocka_unit_test_setup_teardown(test_partial_buffer_allocation, setup, teardown),
		cmocka_unit_test_setup_teardown(test_failure_stage_recovery, setup, teardown),
		cmocka_unit_test_setup_teardown(test_stale_acks, setup, teardown),
		cmocka_unit_test_setup_teardown(test_keepalive_idle, setup, teardown),
		cmocka_unit_test_setup_teardown(test_keepalive_traffic, setup, teardown),
		cmocka_unit_test_setup_teardown(test_keepalive_failure, setup, teardown),
		cmocka_unit_test_setup_teardown(test_keepalive_suback, setup, teardown),
		cmocka_unit_test_setup_teardown(test_keepalive_edges, setup, teardown),
		cmocka_unit_test_setup_teardown(test_keepalive_early_wake, setup, teardown),
		cmocka_unit_test_setup_teardown(test_connack_budget, setup, teardown),
		cmocka_unit_test_setup_teardown(test_puback_budget, setup, teardown),
		cmocka_unit_test_setup_teardown(test_unsuback_budget_exhausted, setup, teardown),
		cmocka_unit_test_setup_teardown(test_silent_suback, setup, teardown),
		cmocka_unit_test_setup_teardown(test_many_unrelated_acks, setup, teardown),
		cmocka_unit_test_setup_teardown(test_split_connack, setup, teardown),
		cmocka_unit_test_setup_teardown(test_split_acks, setup, teardown),
		cmocka_unit_test_setup_teardown(test_ack_tail, setup, teardown),
		cmocka_unit_test_setup_teardown(test_loop_stream, setup, teardown),
		cmocka_unit_test_setup_teardown(test_bad_framing, setup, teardown),
		cmocka_unit_test_setup_teardown(test_invalid_acks, setup, teardown),
		cmocka_unit_test_setup_teardown(test_subscription_grants, setup, teardown),
		cmocka_unit_test_setup_teardown(test_operation_preflight, setup, teardown),
		cmocka_unit_test_setup_teardown(test_filter_capacity, setup, teardown),
		cmocka_unit_test_setup_teardown(test_filter_changed_in_callback, setup, teardown),
		cmocka_unit_test_setup_teardown(test_pending_filter, setup, teardown),
		cmocka_unit_test_setup_teardown(test_puback_without_delivery, setup, teardown),
		cmocka_unit_test_setup_teardown(test_puback_send_failure, setup, teardown),
		cmocka_unit_test_setup_teardown(test_puback_timeout, setup, teardown),
		cmocka_unit_test_setup_teardown(test_puback_failure_during_subscribe, setup,
						teardown),
		cmocka_unit_test_setup_teardown(test_invalid_publish, setup, teardown),
		cmocka_unit_test_setup_teardown(test_fresh_session_clears_filters, setup, teardown),
		cmocka_unit_test_setup_teardown(test_callback_disconnect_keeps_packet, setup,
						teardown),
		cmocka_unit_test_setup_teardown(test_destroy_owns_live_transport, setup, teardown),
		cmocka_unit_test_setup_teardown(test_disconnect_send_failure_still_releases, setup,
						teardown),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
