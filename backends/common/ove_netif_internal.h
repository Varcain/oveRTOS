/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef OVE_NETIF_INTERNAL_H
#define OVE_NETIF_INTERNAL_H

#include "ove/net.h"

/* Snapshot the backend default without acquiring an interface owner. */
int ove_netif_get_default_addr(ove_sockaddr_t *ip, ove_sockaddr_t *gateway,
			       ove_sockaddr_t *netmask);

#endif
