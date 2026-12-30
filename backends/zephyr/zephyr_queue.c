/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/queue.h"
#include "ove/storage.h"
#include "ove/trace.h"
#include "ove_backend_common.h"
#include <zephyr/kernel.h>
#include <string.h>
/* ─── _init / _deinit ────────────────────────────────────────────────── */

int ove_queue_init(ove_queue_t *q, ove_queue_storage_t *storage, void *buffer, size_t item_size,
		   unsigned int max_items)
{
	if (q == NULL || storage == NULL || buffer == NULL || item_size == 0 || max_items == 0 ||
	    item_size > SIZE_MAX / max_items) {
		return OVE_ERR_INVALID_PARAM;
	}

	storage->buffer = (char *)buffer;
	storage->notify_cb = NULL;
	storage->notify_ud = NULL;
	k_msgq_init(&storage->msgq, storage->buffer, item_size, max_items);

	*q = storage;
	return OVE_OK;
}

void ove_queue_deinit(ove_queue_t q)
{
	if (q != NULL) {
		k_msgq_purge(&q->msgq);
#ifdef CONFIG_OBJ_CORE_MSGQ
		k_obj_core_unlink(&q->msgq.obj_core);
#endif
	}
}

/* ─── Operations ─────────────────────────────────────────────────────── */

int ove_queue_send(ove_queue_t q, const void *data, uint64_t timeout_ns)
{
	k_timeout_t timeout;
	int ret;

	__ASSERT(q != NULL, "NULL queue handle");
	if (timeout_ns == OVE_WAIT_FOREVER) {
		timeout = K_FOREVER;
	} else {
		timeout = K_NSEC(timeout_ns);
	}

	/* k_msgq_put() parks the caller while the message queue is full: mark
	 * that wait the same way the receive path and the NuttX backend do, so
	 * a throttled producer is visible as a queue wait on every backend. */
	OVE_TRACE_MARK_CURRENT(OVE_TRACE_PRIM_QUEUE, OVE_TRACE_ACT_WAIT_ENTER, q);
	ret = k_msgq_put(&q->msgq, data, timeout);
	OVE_TRACE_MARK_CURRENT(OVE_TRACE_PRIM_QUEUE, OVE_TRACE_ACT_WAIT_EXIT, q);
	if (ret != 0) {
		return (timeout_ns == 0) ? OVE_ERR_QUEUE_FULL : OVE_ERR_TIMEOUT;
	}
	OVE_TRACE_MARK_CURRENT(OVE_TRACE_PRIM_QUEUE, OVE_TRACE_ACT_POST, q);
	if (q->notify_cb != NULL) {
		q->notify_cb(q->notify_ud);
	}
	return OVE_OK;
}

int ove_queue_receive(ove_queue_t q, void *buf, uint64_t timeout_ns)
{
	k_timeout_t timeout;
	int ret;

	__ASSERT(q != NULL, "NULL queue handle");
	if (timeout_ns == OVE_WAIT_FOREVER) {
		timeout = K_FOREVER;
	} else {
		timeout = K_NSEC(timeout_ns);
	}

	OVE_TRACE_MARK_CURRENT(OVE_TRACE_PRIM_QUEUE, OVE_TRACE_ACT_WAIT_ENTER, q);
	ret = k_msgq_get(&q->msgq, buf, timeout);
	OVE_TRACE_MARK_CURRENT(OVE_TRACE_PRIM_QUEUE, OVE_TRACE_ACT_WAIT_EXIT, q);
	if (ret != 0) {
		return (timeout_ns == 0) ? OVE_ERR_QUEUE_EMPTY : OVE_ERR_TIMEOUT;
	}
	return OVE_OK;
}

int ove_queue_send_from_isr(ove_queue_t q, const void *data)
{
	__ASSERT(q != NULL, "NULL queue handle");
	int ret = k_msgq_put(&q->msgq, data, K_NO_WAIT);
	if (ret != 0) {
		return OVE_ERR_QUEUE_FULL;
	}
	if (q->notify_cb != NULL) {
		q->notify_cb(q->notify_ud);
	}
	return OVE_OK;
}

int ove_queue_receive_from_isr(ove_queue_t q, void *buf)
{
	__ASSERT(q != NULL, "NULL queue handle");
	int ret = k_msgq_get(&q->msgq, buf, K_NO_WAIT);
	if (ret != 0) {
		return OVE_ERR_QUEUE_EMPTY;
	}
	return OVE_OK;
}

int ove_queue_set_notify(ove_queue_t q, ove_notify_cb cb, void *user_data)
{
	if (q == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	q->notify_cb = cb;
	q->notify_ud = user_data;
	return OVE_OK;
}

size_t ove_queue_count(ove_queue_t q)
{
	if (q == NULL) {
		return 0;
	}
	return k_msgq_num_used_get(&q->msgq);
}

size_t ove_queue_count_from_isr(ove_queue_t q)
{
	return ove_queue_count(q);
}

size_t ove_queue_capacity(ove_queue_t q)
{
	if (q == NULL) {
		return 0;
	}
	return q->msgq.max_msgs;
}
