/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include "ove_ns_to_ticks.h"
#include <lwip/sockets.h>

static void (*check)(bool, const char *);
static ove_socket_storage_t endpoint = {.fd = 3};
static int64_t option_ms, observed_ms, select_ms;
static int mode, fail_cmd, connects, selects, reads;
static int recv_flags;
static enum { WOULD_BLOCK, FAIL_OPTION, SUCCESS } outcome;

#ifndef lwip_htons
u16_t lwip_htons(u16_t value)
{
	return PP_HTONS(value);
}
#endif

static int64_t milliseconds(const struct timeval *tv)
{
	check(tv->tv_sec >= 0 && tv->tv_usec >= 0 && tv->tv_usec < 1000000 &&
		      tv->tv_usec % 1000 == 0,
	      "normalized whole millisecond timeval");
	return (int64_t)tv->tv_sec * 1000 + tv->tv_usec / 1000;
}

int lwip_setsockopt(int fd, int level, int name, const void *value, socklen_t len)
{
	check(fd == endpoint.fd && level == SOL_SOCKET && name == SO_RCVTIMEO &&
		      len == sizeof(struct timeval),
	      "receive timeout option on the active descriptor");
	if (outcome == FAIL_OPTION) {
		errno = EINVAL;
		return -1;
	}
	option_ms = milliseconds(value);
	return 0;
}

static int receive(int fd)
{
	check(fd == endpoint.fd, "receive descriptor");
	++reads;
	observed_ms = option_ms;
	errno = EWOULDBLOCK;
	return outcome == SUCCESS ? 1 : -1;
}

int lwip_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
	return receive(fd);
}
ssize_t lwip_recv(int fd, void *data, size_t len, int flags)
{
	recv_flags = flags;
	return receive(fd);
}
ssize_t lwip_recvfrom(int fd, void *data, size_t len, int flags, struct sockaddr *addr,
		      socklen_t *addrlen)
{
	return receive(fd);
}

int lwip_fcntl(int fd, int cmd, int value)
{
	if (cmd == fail_cmd) {
		errno = EINVAL;
		return -1;
	}
	if (cmd == F_GETFL)
		return mode;
	mode = value;
	return 0;
}

int lwip_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	++connects;
	if (!(mode & O_NONBLOCK))
		return 0;
	errno = EINPROGRESS;
	return -1;
}

int lwip_getsockopt(int fd, int level, int name, void *value, socklen_t *len)
{
	check(false, "no SO_ERROR query after select timeout");
	return -1;
}

int lwip_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv)
{
	++selects;
	select_ms = tv ? milliseconds(tv) : -1;
	if (r)
		FD_ZERO(r);
	if (w)
		FD_ZERO(w);
	if (e)
		FD_ZERO(e);
	return 0;
}

static const struct {
	uint64_t ns;
	int64_t ms;
} waits[] = {
	{OVE_MS(42), 42},
	{OVE_WAIT_FOREVER, 0},
	{OVE_MS(2), 2},
	{0, 0},
	{1, 1},
	{999, 1},
	{1000, 1},
	{999999, 1},
	{1000000, 1},
	{1000001, 2},
	{999999999, 1000},
	{OVE_MS(INT32_MAX) - 1, INT32_MAX},
	{OVE_MS(INT32_MAX) + 1, INT32_MAX},
	{UINT64_MAX - 1, INT32_MAX},
};

enum operation { ACCEPT, RECV, RECVFROM };

static void receive_case(enum operation op, uint64_t ns, int64_t ms)
{
	ove_socket_storage_t storage = {0};
	ove_socket_t client = NULL;
	char byte;
	size_t count = 0;
	reads = 0;
	recv_flags = -1;
	int rc;
	if (op == ACCEPT)
		rc = ove_socket_accept(&endpoint, &client, &storage, ns);
	else if (op == RECV)
		rc = ove_socket_recv(&endpoint, &byte, 1, &count, ns);
	else
		rc = ove_socket_recvfrom(&endpoint, &byte, 1, &count, NULL, ns);
	if (outcome == FAIL_OPTION) {
		check(rc == OVE_ERR_NOT_SUPPORTED && !reads && !client && !count,
		      "failed timeout setup prevents I/O and output changes");
		return;
	}
	check(reads == 1 && observed_ms == ms,
	      ns == OVE_WAIT_FOREVER ? "FOREVER clears prior receive timeout"
				     : "receive observes requested finite timeout");
	if (op == RECV)
		check(recv_flags == (ns == 0 ? MSG_DONTWAIT : 0),
		      "recv uses MSG_DONTWAIT only for zero timeout");
	if (outcome == SUCCESS)
		check(rc == OVE_OK &&
			      (op == ACCEPT ? client == &storage && client->fd == 1 : count == 1),
		      "successful receive or accept preserves output");
	else
		check(rc == OVE_ERR_TIMEOUT, "would-block maps to timeout");
}

void socket_cases(void (*observer)(bool, const char *))
{
	check = observer;
	for (enum operation op = ACCEPT; op <= RECVFROM; ++op) {
		outcome = WOULD_BLOCK;
		for (unsigned i = 0; i < sizeof(waits) / sizeof(waits[0]); ++i)
			receive_case(op, waits[i].ns, waits[i].ms);
		outcome = FAIL_OPTION;
		receive_case(op, OVE_MS(42), 42);
		receive_case(op, OVE_WAIT_FOREVER, 0);
		outcome = SUCCESS;
		receive_case(op, OVE_MS(2), 2);
		if (op == RECV)
			receive_case(op, 0, 0);
	}

	ove_sockaddr_t addr = {.family = OVE_AF_INET};
	for (unsigned i = 0; i < sizeof(waits) / sizeof(waits[0]); ++i) {
		uint64_t ns = waits[i].ns;
		bool forever = ns == OVE_WAIT_FOREVER;
		unsigned events = 99;
		selects = 0;
		check(ove_socket_poll(&endpoint, OVE_SOCK_POLLIN, &events, ns) == OVE_OK &&
			      !events && selects == 1 && select_ms == (forever ? -1 : waits[i].ms),
		      "poll submits exact timeout or NULL");
		selects = connects = 0;
		int result = ove_socket_connect(&endpoint, &addr, ns);
		check(connects == 1 && mode == 0 &&
			      (forever ? result == OVE_OK && !selects
				       : result == OVE_ERR_TIMEOUT && selects == 1 &&
						 select_ms == waits[i].ms),
		      "connect uses bounded select or direct FOREVER and restores mode");
	}
	const int commands[] = {F_GETFL, F_SETFL};
	for (unsigned i = 0; i < 2; ++i) {
		connects = 0;
		fail_cmd = commands[i];
		check(ove_socket_connect(&endpoint, &addr, 1) == OVE_ERR_NOT_SUPPORTED && !connects,
		      "failed mode setup prevents connect");
	}

	const uint32_t budgets[] = {0, 1, 65536, 1431655765, INT32_MAX, UINT32_MAX};
	for (unsigned i = 0; i < sizeof(budgets) / sizeof(budgets[0]); ++i) {
		uint32_t timeout = budgets[i];
		uint64_t ticks = ((uint64_t)timeout * configTICK_RATE_HZ + 999) / 1000;
		if (ticks >= portMAX_DELAY)
			ticks = portMAX_DELAY - 1;
		TickType_t actual = ove_lwip_wait_ticks(timeout);
		check(actual == (timeout ? ticks : portMAX_DELAY), "lwIP finite tick saturation");
	}
}
