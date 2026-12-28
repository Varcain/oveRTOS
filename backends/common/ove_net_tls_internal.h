/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef OVE_NET_TLS_INTERNAL_H
#define OVE_NET_TLS_INTERNAL_H

#include "ove/net_tls.h"

#if defined(CONFIG_OVE_NET_MQTT) && defined(CONFIG_OVE_NET_TLS)
int ove_tls_recv_timed(ove_tls_t tls, void *buf, size_t len, size_t *received, uint64_t timeout_ns);
#endif

#endif
