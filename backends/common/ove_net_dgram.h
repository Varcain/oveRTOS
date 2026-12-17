/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef OVE_NET_DGRAM_H
#define OVE_NET_DGRAM_H

#include "ove_config.h"

#if defined(CONFIG_OVE_LINUX_NET)
#include "ove/net.h"

/* Nonblocking UDP receive for LXP. The adapter supplies a positive capacity.
 * Return the packet length including any tail beyond the buffer. */
int ove_net_recv_dgram(ove_socket_t sock, void *buf, size_t len, size_t *full, ove_sockaddr_t *src,
		       int peek);
#endif

#endif /* OVE_NET_DGRAM_H */
