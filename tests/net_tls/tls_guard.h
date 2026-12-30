/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef OVE_TEST_TLS_GUARD_H
#define OVE_TEST_TLS_GUARD_H

#include "ove_net_tls_internal.h"
#include "mbedtls/asn1.h"
#include "mbedtls/bignum.h"

/* Other tests run real clients and servers concurrently. Only intercept
 * calls on the thread running the injected session. */
static _Thread_local struct {
	int active;
	int setups;
	int handshake_result;
	int io_result;
	int reads;
	int writes;
	int short_first;
	const unsigned char *data[2];
	size_t len[2];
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
	int i = probe.writes++;
	if (i >= 2)
		return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
	probe.data[i] = buf;
	probe.len[i] = len;
	if (probe.short_first && i == 0)
		return 1;
	return probe.io_result;
}

int __wrap_mbedtls_ssl_close_notify(mbedtls_ssl_context *ssl)
{
	if (!probe.active)
		return __real_mbedtls_ssl_close_notify(ssl);
	probe.alerts++;
	return 0;
}

enum tls_operation { HANDSHAKE, SEND, RECV, TIMED_RECV, CLOSE, SEND_ALL, SEND_EMPTY };

struct tls_case {
	enum tls_operation op;
	int result;
	int expected;
};

static void check_tls_io(const struct tls_case *cases, size_t n)
{
	ove_tls_storage_t storage;
	ove_socket_storage_t socket_storage;
	ove_tls_config_t cfg = {.allow_insecure = 1};
	unsigned char buf[3] = {0};

	for (size_t i = 0; i < n; ++i) {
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
		case CLOSE:
			first = ove_tls_send(tls, buf, sizeof(buf), &count);
			break;
		case RECV:
			first = ove_tls_recv(tls, buf, sizeof(buf), &count);
			break;
		case TIMED_RECV:
			first = ove_tls_recv_timed(tls, buf, sizeof(buf), &count, 0);
			break;
		case SEND_ALL:
			probe.short_first = 1;
			first = ove_tls_send(tls, buf, sizeof(buf), NULL);
			break;
		case SEND_EMPTY:
			first = ove_tls_send(tls, buf, 0, NULL);
			break;
		}
		if (cases[i].expected == OVE_OK)
			ove_tls_close(tls);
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
		if (op == SEND_ALL) {
			assert_int_equal(probe.writes, 2);
			assert_ptr_equal(probe.data[0], buf);
			assert_int_equal(probe.len[0], sizeof(buf));
			assert_ptr_equal(probe.data[1], buf + 1);
			assert_int_equal(probe.len[1], sizeof(buf) - 1);
		} else {
			assert_int_equal(probe.writes,
					 op == SEND || op == CLOSE || op == SEND_EMPTY);
		}
		assert_int_equal(probe.alerts, cases[i].expected == OVE_OK);
		assert_int_equal(probe.setups, 1);
		assert_true(repeat < 0);
		assert_int_equal(send_rc, OVE_ERR_NET_CLOSED);
		assert_int_equal(recv_rc, OVE_ERR_NET_CLOSED);
		assert_int_equal(timed_rc, OVE_ERR_NET_CLOSED);
		if (op == CLOSE)
			assert_int_equal(count, 1);
	}
}

static void test_tls_terminal_io(void **state)
{
	(void)state;
	const struct tls_case cases[] = {
		{SEND, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{SEND, 0, OVE_ERR_NOT_SUPPORTED},
		{RECV, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{RECV, 0, OVE_ERR_NET_CLOSED},
		{RECV, MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY, OVE_ERR_NET_CLOSED},
		{TIMED_RECV, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{HANDSHAKE, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{CLOSE, 1, OVE_OK}, /* A counted short write still permits a shutdown alert. */
		{SEND_EMPTY, 0, OVE_OK},
	};
	check_tls_io(cases, sizeof(cases) / sizeof(cases[0]));
}

static void test_tls_uncounted_send(void **state)
{
	(void)state;
	const struct tls_case cases[] = {
		{SEND_ALL, 2, OVE_OK},
		{SEND_ALL, 0, OVE_ERR_NOT_SUPPORTED},
		{SEND_ALL, MBEDTLS_ERR_SSL_INTERNAL_ERROR, OVE_ERR_NOT_SUPPORTED},
		{SEND_ALL, MBEDTLS_ERR_SSL_ALLOC_FAILED, OVE_ERR_NO_MEMORY},
	};
	check_tls_io(cases, sizeof(cases) / sizeof(cases[0]));
}

static void test_tls_io_no_memory(void **state)
{
	(void)state;
	const int errors[] = {
		MBEDTLS_ERR_SSL_ALLOC_FAILED,
		MBEDTLS_ERR_X509_INVALID_FORMAT + MBEDTLS_ERR_ASN1_ALLOC_FAILED,
		MBEDTLS_ERR_PK_INVALID_PUBKEY + MBEDTLS_ERR_MPI_ALLOC_FAILED,
		PSA_ERROR_INSUFFICIENT_MEMORY,
	};
	for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
		const struct tls_case cases[] = {
			{HANDSHAKE, errors[i], OVE_ERR_NO_MEMORY},
			{SEND, errors[i], OVE_ERR_NO_MEMORY},
			{RECV, errors[i], OVE_ERR_NO_MEMORY},
			{TIMED_RECV, errors[i], OVE_ERR_NO_MEMORY},
		};
		check_tls_io(cases, sizeof(cases) / sizeof(cases[0]));
	}
}

#endif
