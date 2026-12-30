/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include "lwip/tcpip.h"

/* Called under the interface claim until the TCP/IP task starts. */
bool ove_lwip_start_tcpip(tcpip_init_done_fn done);
