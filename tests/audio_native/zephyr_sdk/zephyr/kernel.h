/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_ZEPHYR_KERNEL_H
#define TEST_AUDIO_ZEPHYR_KERNEL_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_NUM_PREEMPT_PRIORITIES 32
#define BUILD_ASSERT(cond, msg) _Static_assert(cond, msg)
#define ARG_UNUSED(x) ((void)(x))

#ifdef TEST_NO_CODEC
#define DT_NODELABEL(x) x
#define DT_NODE_EXISTS(x) 1
#define DT_NODE_HAS_COMPAT(n, c) 0
#define DT_NODE_HAS_STATUS(n, s) 0
#define DEVICE_DT_GET(node) (&stub_devices[0])
#else
#define DT_NODELABEL(x) DT_##x
#define DT_i2s_rxtx 0
#define DT_i2s_rx 1
#define DT_i2s_tx 2
#define DT_audio_codec 3
#define DT_NODE_EXISTS(x) ((x) != 0)
#define DT_NODE_HAS_COMPAT(n, c) 1
#define DT_NODE_HAS_STATUS(n, s) 1
#define DEVICE_DT_GET(node) (&stub_devices[node])
#define DT_REG_ADDR(node) ((node) == DT_audio_codec ? 0x1au : (uintptr_t) & blocks[node])
#endif

#define K_NO_WAIT 0
#define K_FOREVER (-1)
#define K_MSEC(ms) (ms)

struct device {
	int dummy;
};

extern const struct device stub_devices[4];

struct k_mem_slab {
	int dummy;
};

struct k_sem {
	int count;
};

struct k_thread {
	void (*entry)(void *, void *, void *);
	int prio;
};

typedef struct k_thread *k_tid_t;
typedef int atomic_t;

#define K_MEM_SLAB_DEFINE_IN_SECT_STATIC(name, sect, bsz, cnt, al) static struct k_mem_slab name
#define K_SEM_DEFINE(name, init, limit) struct k_sem name = {.count = (init)}
#define K_THREAD_DEFINE(name, stack, fn, p1, p2, p3, prio_, opts, delay)      \
	static struct k_thread name##_obj = {.entry = (fn), .prio = (prio_)}; \
	static k_tid_t const name = &name##_obj

bool device_is_ready(const struct device *dev);
int k_mem_slab_alloc(struct k_mem_slab *slab, void **mem, int timeout);
void k_mem_slab_free(struct k_mem_slab *slab, void *mem);
int k_sem_take(struct k_sem *sem, int timeout);
void k_sem_give(struct k_sem *sem);
void k_sem_reset(struct k_sem *sem);
void k_sleep(int ms);
void k_msleep(int ms);
void k_wakeup(k_tid_t thread);
void k_thread_priority_set(k_tid_t thread, int prio);

static inline int atomic_get(const atomic_t *t)
{
	return __atomic_load_n(t, __ATOMIC_SEQ_CST);
}

static inline int atomic_set(atomic_t *t, int v)
{
	return __atomic_exchange_n(t, v, __ATOMIC_SEQ_CST);
}

static inline bool atomic_cas(atomic_t *t, int old_v, int new_v)
{
	return __atomic_compare_exchange_n(t, &old_v, new_v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

#endif /* TEST_AUDIO_ZEPHYR_KERNEL_H */
