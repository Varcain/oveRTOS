/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef OVE_NET_DGRAM_H
#define OVE_NET_DGRAM_H

#include "ove_config.h"

#if defined(CONFIG_OVE_LINUX_NET)
#include "lxp/lxp_net_ops.h"
#include "ove/net.h"

/* Fill the available fields of LXP's zeroed stream snapshot. */
int ove_net_tcp_info(ove_socket_t sock, lxp_tcp_info_t *info);

int ove_net_set_reuseaddr(ove_socket_t sock, int enabled);

/* LXP buffer options. Zero queries the size, positive values request it. */
int ove_net_buffer(ove_socket_t sock, ove_sock_type_t type, int tx, int *bytes);

/* Fixed budgets are shared ceilings, with no per-socket reservation. */
static inline int ove_net_fixed_buffer(int *bytes, int64_t capacity)
{
	if (capacity <= 0 || capacity > INT32_MAX)
		return OVE_ERR_NOT_SUPPORTED;
	if (*bytes > capacity)
		return OVE_ERR_INVALID_PARAM;
	*bytes = (int)capacity;
	return OVE_OK;
}

/* Nonblocking UDP receive for LXP. The adapter supplies a positive capacity.
 * Return the packet length including any tail beyond the buffer. */
int ove_net_recv_dgram(ove_socket_t sock, void *buf, size_t len, size_t *full, ove_sockaddr_t *src,
		       int peek);
#endif

#endif /* OVE_NET_DGRAM_H */
