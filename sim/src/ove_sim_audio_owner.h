/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_SIM_AUDIO_OWNER_H
#define OVE_SIM_AUDIO_OWNER_H

#include "ove/audio.h"

/* Each simulator links one device driver. Different graphs contend for
 * its shared transport. Only the owner's serialized control calls access
 * the direction mask and register or destroy nodes. */
static struct ove_audio_graph *sim_audio_owner;
static unsigned int sim_audio_directions;

static int sim_audio_add(struct ove_audio_graph *g, const struct ove_audio_node_ops *ops, void *ctx,
			 const char *name, size_t len, enum ove_audio_node_type type)
{
	if (g->state != OVE_AUDIO_GRAPH_IDLE)
		return OVE_ERR_NOT_SUPPORTED;
	if (g->node_count >= OVE_AUDIO_GRAPH_MAX_NODES)
		return OVE_ERR_QUEUE_FULL;

	struct ove_audio_graph *owner = NULL;
	if (!__atomic_compare_exchange_n(&sim_audio_owner, &owner, g, 0, __ATOMIC_ACQUIRE,
					 __ATOMIC_RELAXED) &&
	    owner != g)
		return OVE_ERR_BUSY;

	unsigned int bit = 1u << type;
	if (sim_audio_directions & bit)
		return OVE_ERR_BUSY;

	int idx = ove_audio_graph_add_node_n(g, ops, ctx, name, len, type);
	if (idx >= 0)
		sim_audio_directions |= bit;
	else if (!owner)
		__atomic_store_n(&sim_audio_owner, NULL, __ATOMIC_RELEASE);
	return idx;
}

static void sim_audio_release(enum ove_audio_node_type type, void (*close_transport)(void))
{
	sim_audio_directions &= ~(1u << type);
	if (sim_audio_directions)
		return;
	if (close_transport)
		close_transport();
	__atomic_store_n(&sim_audio_owner, NULL, __ATOMIC_RELEASE);
}

#endif /* OVE_SIM_AUDIO_OWNER_H */
