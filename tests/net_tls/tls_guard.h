/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef OVE_TEST_TLS_GUARD_H
#define OVE_TEST_TLS_GUARD_H

#include "ove_net_tls_internal.h"

/* Other tests run real clients and servers concurrently. Only intercept
 * calls on the thread running the injected session. */
static _Thread_local struct {
	int active;
	int setups;
	int handshake_result;
	int io_result;
	int reads;
	int writes;
	int alerts;
} probe;

int __real_mbedtls_ssl_setup(mbedtls_ssl_context *, const mbedtls_ssl_config *);
int __real_mbedtls_ssl_handshake(mbedtls_ssl_context *);
int __real_mbedtls_ssl_read(mbedtls_ssl_context *, unsigned char *, size_t);
int __real_mbedtls_ssl_write(mbedtls_ssl_context *, const unsigned char *, size_t);
int __real_mbedtls_ssl_close_notify(mbedtls_ssl_context *);

int __wrap_mbedtls_ssl_setup(mbedtls_ssl_context *ssl, const mbedtls_ssl_config *conf)
{
	if (!probe.active)
		return __real_mbedtls_ssl_setup(ssl, conf);
	probe.setups++;
	return 0;
}

int __wrap_mbedtls_ssl_handshake(mbedtls_ssl_context *ssl)
{
	return probe.active ? probe.handshake_result : __real_mbedtls_ssl_handshake(ssl);
}

int __wrap_mbedtls_ssl_read(mbedtls_ssl_context *ssl, unsigned char *buf, size_t len)
{
	if (!probe.active)
		return __real_mbedtls_ssl_read(ssl, buf, len);
	probe.reads++;
	return probe.io_result;
}

int __wrap_mbedtls_ssl_write(mbedtls_ssl_context *ssl, const unsigned char *buf, size_t len)
{
	if (!probe.active)
		return __real_mbedtls_ssl_write(ssl, buf, len);
	probe.writes++;
	return probe.io_result;
}

int __wrap_mbedtls_ssl_close_notify(mbedtls_ssl_context *ssl)
{
	if (!probe.active)
		return __real_mbedtls_ssl_close_notify(ssl);
	probe.alerts++;
	return 0;
}

enum tls_operation { HANDSHAKE, SEND, RECV, TIMED_RECV, CLOSE };

static void test_tls_terminal_io(void **state)
{
	(void)state;
	const struct {
		enum tls_operation op;
		int result;
		int expected;
	} cases[] = {
		{SEND, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{SEND, 0, OVE_ERR_NOT_SUPPORTED},
		{RECV, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{RECV, 0, OVE_ERR_NET_CLOSED},
		{RECV, MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY, OVE_ERR_NET_CLOSED},
		{TIMED_RECV, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{HANDSHAKE, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{CLOSE, 1, OVE_OK},
	};
	ove_tls_storage_t storage;
	ove_socket_storage_t socket_storage;
	ove_tls_config_t cfg = {.allow_insecure = 1};
	unsigned char buf[2] = {0};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		ove_tls_t tls;
		ove_socket_t sock;
		assert_int_equal(ove_socket_open(&sock, &socket_storage, OVE_AF_INET,
						 OVE_SOCK_STREAM),
				 OVE_OK);
		assert_int_equal(ove_tls_init(&tls, &storage), OVE_OK);
		memset(&probe, 0, sizeof(probe));
		probe.active = 1;
		enum tls_operation op = cases[i].op;
		if (op == HANDSHAKE)
			probe.handshake_result = cases[i].result;
		int first = ove_tls_handshake(tls, sock, &cfg);
		probe.io_result = cases[i].result;
		size_t count = 0;
		switch (op) {
		case HANDSHAKE:
			break;
		case SEND:
			first = ove_tls_send(tls, buf, sizeof(buf), &count);
			break;
		case RECV:
			first = ove_tls_recv(tls, buf, sizeof(buf), &count);
			break;
		case TIMED_RECV:
			first = ove_tls_recv_timed(tls, buf, sizeof(buf), &count, 0);
			break;
		case CLOSE:
			/* A short write still permits a shutdown alert. */
			first = ove_tls_send(tls, buf, sizeof(buf), &count);
			ove_tls_close(tls);
			break;
		}
		probe.io_result = 1;
		int send_rc = ove_tls_send(tls, buf, 1, NULL);
		int recv_rc = ove_tls_recv(tls, buf, 1, NULL);
		int timed_rc = ove_tls_recv_timed(tls, buf, 1, NULL, 0);
		ove_tls_close(tls);
		int repeat = ove_tls_handshake(tls, sock, &cfg);
		ove_tls_deinit(tls);
		ove_socket_close(sock);
		probe.active = 0;

		assert_int_equal(first, cases[i].expected);
		assert_int_equal(probe.reads, op == RECV || op == TIMED_RECV);
		assert_int_equal(probe.writes, op == SEND || op == CLOSE);
		assert_int_equal(probe.alerts, op == CLOSE);
		assert_int_equal(probe.setups, 1);
		assert_true(repeat < 0);
		assert_int_equal(send_rc, OVE_ERR_NET_CLOSED);
		assert_int_equal(recv_rc, OVE_ERR_NET_CLOSED);
		assert_int_equal(timed_rc, OVE_ERR_NET_CLOSED);
		if (op == CLOSE)
			assert_int_equal(count, 1);
	}
}

#endif
