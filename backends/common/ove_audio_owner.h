/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_AUDIO_OWNER_H
#define OVE_AUDIO_OWNER_H

#include "ove/audio.h"

/* Each build links one audio device driver. Different graphs contend for its
 * shared hardware or transport. Only the owner's serialized control calls
 * access the direction mask and register or destroy nodes. */
static struct ove_audio_graph *ove_audio_owner;
static unsigned int ove_audio_directions;

static inline int ove_audio_owner_claim(struct ove_audio_graph *g, enum ove_audio_node_type type)
{
	if (g->state != OVE_AUDIO_GRAPH_IDLE)
		return OVE_ERR_NOT_SUPPORTED;
	if (g->node_count >= OVE_AUDIO_GRAPH_MAX_NODES)
		return OVE_ERR_QUEUE_FULL;

	struct ove_audio_graph *owner = NULL;
	if (!__atomic_compare_exchange_n(&ove_audio_owner, &owner, g, 0, __ATOMIC_ACQUIRE,
					 __ATOMIC_RELAXED) &&
	    owner != g)
		return OVE_ERR_BUSY;

	unsigned int bit = 1u << (unsigned int)type;
	if (ove_audio_directions & bit)
		return OVE_ERR_BUSY;

	ove_audio_directions |= bit;
	return OVE_OK;
}

static inline void ove_audio_owner_release(enum ove_audio_node_type type,
					   void (*on_last_release)(void))
{
	ove_audio_directions &= ~(1u << (unsigned int)type);
	if (ove_audio_directions)
		return;
	if (on_last_release)
		on_last_release();
	__atomic_store_n(&ove_audio_owner, NULL, __ATOMIC_RELEASE);
}

static inline int ove_audio_owner_add(struct ove_audio_graph *g,
				      const struct ove_audio_node_ops *ops, void *ctx,
				      const char *name, size_t len, enum ove_audio_node_type type)
{
	int rc = ove_audio_owner_claim(g, type);
	if (rc != OVE_OK)
		return rc;

	int idx = ove_audio_graph_add_node_n(g, ops, ctx, name, len, type);
	if (idx < 0)
		ove_audio_owner_release(type, NULL);
	return idx;
}

#endif /* OVE_AUDIO_OWNER_H */
