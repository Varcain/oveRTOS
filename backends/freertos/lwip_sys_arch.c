/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * lwIP sys_arch port for FreeRTOS.
 *
 * Provides the OS abstraction layer required by lwIP when NO_SYS=0.
 * Supports both heap-based and zero-heap (static pool) allocation.
 */

#include "ove_config.h"
#include "lwip/sys.h"
#include "lwip/opt.h"
#include "lwip/stats.h"

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "ove_ns_to_ticks.h"
#include "ove_lwip_start.h"
#include <string.h>

/* ── Zero-heap static pools ─────────────────────────────────── */

#ifdef CONFIG_OVE_ZERO_HEAP

#ifndef CONFIG_OVE_NET_LWIP_SYS_SEM_POOL
#define CONFIG_OVE_NET_LWIP_SYS_SEM_POOL 16
#endif
#ifndef CONFIG_OVE_NET_LWIP_SYS_MUTEX_POOL
#define CONFIG_OVE_NET_LWIP_SYS_MUTEX_POOL 8
#endif
#ifndef CONFIG_OVE_NET_LWIP_SYS_MBOX_POOL
#define CONFIG_OVE_NET_LWIP_SYS_MBOX_POOL 16
#endif
#ifndef CONFIG_OVE_NET_LWIP_SYS_THREAD_POOL
#define CONFIG_OVE_NET_LWIP_SYS_THREAD_POOL 4
#endif
#ifndef CONFIG_OVE_NET_LWIP_SYS_THREAD_STACK
#define CONFIG_OVE_NET_LWIP_SYS_THREAD_STACK 8192
#endif

/* A reserved slot has no published handle while native creation or
 * deletion runs outside the task critical section. */
struct pool_slot {
	void *handle;
	int reserved;
};

static int pool_reserve(struct pool_slot *slots, int count)
{
	int index = -1;
	taskENTER_CRITICAL();
	for (int i = 0; i < count; ++i) {
		if (!slots[i].reserved) {
			slots[i].reserved = 1;
			index = i;
			break;
		}
	}
	taskEXIT_CRITICAL();
	return index;
}

/* A NULL handle releases a failed creation or a completed deletion. */
static void pool_publish(struct pool_slot *slot, void *handle)
{
	taskENTER_CRITICAL();
	slot->handle = handle;
	slot->reserved = handle != NULL;
	taskEXIT_CRITICAL();
}

static struct pool_slot *pool_detach(struct pool_slot *slots, int count, void *handle)
{
	if (!handle)
		return NULL;
	struct pool_slot *slot = NULL;
	taskENTER_CRITICAL();
	for (int i = 0; i < count; ++i) {
		if (slots[i].handle == handle) {
			slot = &slots[i];
			slot->handle = NULL;
			break;
		}
	}
	taskEXIT_CRITICAL();
	return slot;
}

static struct pool_slot s_sem_slots[CONFIG_OVE_NET_LWIP_SYS_SEM_POOL];
static StaticSemaphore_t s_sem_pool[CONFIG_OVE_NET_LWIP_SYS_SEM_POOL];

static struct pool_slot s_mtx_slots[CONFIG_OVE_NET_LWIP_SYS_MUTEX_POOL];
static StaticSemaphore_t s_mtx_pool[CONFIG_OVE_NET_LWIP_SYS_MUTEX_POOL];

static struct pool_slot s_mbox_slots[CONFIG_OVE_NET_LWIP_SYS_MBOX_POOL];
static struct {
	StaticQueue_t buf;
	uint8_t storage[CONFIG_OVE_NET_LWIP_SYS_MBOX_DEPTH * sizeof(void *)];
} s_mbox_pool[CONFIG_OVE_NET_LWIP_SYS_MBOX_POOL];

#define THREAD_STACK_WORDS (CONFIG_OVE_NET_LWIP_SYS_THREAD_STACK / sizeof(StackType_t))
static struct pool_slot s_thread_slots[CONFIG_OVE_NET_LWIP_SYS_THREAD_POOL];
static struct {
	StaticTask_t tcb;
	StackType_t stack[THREAD_STACK_WORDS];
} s_thread_pool[CONFIG_OVE_NET_LWIP_SYS_THREAD_POOL];

#endif /* CONFIG_OVE_ZERO_HEAP */

/* ---------- Initialisation ---------- */

void sys_init(void)
{
}

/* ---------- Time ---------- */

/* Task context only. Sample the tick and overflow count together, then
 * convert outside the kernel critical section. A null start requests the
 * wrapping clock. Successful waits reserve SYS_ARCH_TIMEOUT for failure. */
static u32_t clock_ms(const TimeOut_t *start)
{
	TimeOut_t end;
	vTaskSetTimeOutState(&end);
	uint32_t wraps = (uint32_t)end.xOverflowCount;
	TickType_t ticks = end.xTimeOnEntering;
	if (start) {
		wraps -= (uint32_t)start->xOverflowCount;
		if (ticks < start->xTimeOnEntering)
			--wraps;
		ticks -= start->xTimeOnEntering;
		/* Even at UINT32_MAX Hz a full 64-bit cycle exceeds the cap. */
		if (sizeof(TickType_t) == sizeof(uint64_t) && wraps)
			return SYS_ARCH_TIMEOUT - 1;
	}

	/* A cycle is portMAX_DELAY + 1 ticks. Split it before adding one
	 * so even a 64-bit cycle contributes its fractional seconds. With
	 * 32-bit rates and wrap counts the remainders fit in uint64_t. */
	const uint64_t hz = configTICK_RATE_HZ;
	const uint64_t cycle_remainder = portMAX_DELAY % hz + 1;
	uint64_t remainder = wraps * cycle_remainder + ticks % hz;
	uint64_t seconds = wraps * (portMAX_DELAY / hz) + ticks / hz + remainder / hz;
	if (start && seconds > UINT32_MAX / 1000)
		return SYS_ARCH_TIMEOUT - 1;

	/* Only the clock can overflow here, and it needs just the low 32 bits. */
	uint64_t ms = seconds * 1000 + (remainder % hz) * 1000 / hz;
	return start && ms >= SYS_ARCH_TIMEOUT ? SYS_ARCH_TIMEOUT - 1 : (u32_t)ms;
}

u32_t sys_now(void)
{
	return clock_ms(NULL);
}

/* ---------- Semaphores ---------- */

err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
#ifdef CONFIG_OVE_ZERO_HEAP
	int i = pool_reserve(s_sem_slots, CONFIG_OVE_NET_LWIP_SYS_SEM_POOL);
	*sem = NULL;
	if (i >= 0) {
		*sem = xSemaphoreCreateCountingStatic(0xFFFF, count, &s_sem_pool[i]);
		pool_publish(&s_sem_slots[i], *sem);
	}
#else
	*sem = xSemaphoreCreateCounting(0xFFFF, count);
#endif
	return *sem ? ERR_OK : ERR_MEM;
}

void sys_sem_free(sys_sem_t *sem)
{
#ifdef CONFIG_OVE_ZERO_HEAP
	struct pool_slot *slot = pool_detach(s_sem_slots, CONFIG_OVE_NET_LWIP_SYS_SEM_POOL, *sem);
	if (slot) {
		vSemaphoreDelete(*sem);
		pool_publish(slot, NULL);
	}
#else
	if (*sem)
		vSemaphoreDelete(*sem);
#endif
}

void sys_sem_signal(sys_sem_t *sem)
{
	xSemaphoreGive(*sem);
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
	TickType_t ticks = ove_lwip_wait_ticks(timeout);
	TimeOut_t start;
	vTaskSetTimeOutState(&start);
	if (xSemaphoreTake(*sem, ticks) == pdTRUE)
		return clock_ms(&start);
	return SYS_ARCH_TIMEOUT;
}

int sys_sem_valid(sys_sem_t *sem)
{
	return (*sem != NULL) ? 1 : 0;
}

void sys_sem_set_invalid(sys_sem_t *sem)
{
	*sem = NULL;
}

/* The interface claim serializes startup. Only the task inside tcpip_init
 * may consume the reserved handles or save the failed worker entry. */
static TaskHandle_t s_tcpip_starter;
static sys_mutex_t s_mem_mutex, s_core_mutex;
static sys_mbox_t s_tcpip_mbox;

static bool tcpip_starter(void)
{
	TaskHandle_t starter = __atomic_load_n(&s_tcpip_starter, __ATOMIC_ACQUIRE);
	return starter && starter == xTaskGetCurrentTaskHandle();
}

/* ---------- Mutexes ---------- */

err_t sys_mutex_new(sys_mutex_t *mutex)
{
	if (tcpip_starter()) {
		sys_mutex_t *reserved = s_mem_mutex ? &s_mem_mutex : &s_core_mutex;
		if (*reserved) {
			*mutex = *reserved;
			*reserved = NULL;
			return ERR_OK;
		}
	}
#ifdef CONFIG_OVE_ZERO_HEAP
	int i = pool_reserve(s_mtx_slots, CONFIG_OVE_NET_LWIP_SYS_MUTEX_POOL);
	*mutex = NULL;
	if (i >= 0) {
		*mutex = xSemaphoreCreateMutexStatic(&s_mtx_pool[i]);
		pool_publish(&s_mtx_slots[i], *mutex);
	}
#else
	*mutex = xSemaphoreCreateMutex();
#endif
	return *mutex ? ERR_OK : ERR_MEM;
}

void sys_mutex_free(sys_mutex_t *mutex)
{
#ifdef CONFIG_OVE_ZERO_HEAP
	struct pool_slot *slot =
		pool_detach(s_mtx_slots, CONFIG_OVE_NET_LWIP_SYS_MUTEX_POOL, *mutex);
	if (slot) {
		vSemaphoreDelete(*mutex);
		pool_publish(slot, NULL);
	}
#else
	if (*mutex)
		vSemaphoreDelete(*mutex);
#endif
}

void sys_mutex_lock(sys_mutex_t *mutex)
{
	xSemaphoreTake(*mutex, portMAX_DELAY);
}

void sys_mutex_unlock(sys_mutex_t *mutex)
{
	xSemaphoreGive(*mutex);
}

int sys_mutex_valid(sys_mutex_t *mutex)
{
	return (*mutex != NULL) ? 1 : 0;
}

void sys_mutex_set_invalid(sys_mutex_t *mutex)
{
	*mutex = NULL;
}

/* ---------- Mailboxes ---------- */

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
	if (size == TCPIP_MBOX_SIZE && tcpip_starter() && s_tcpip_mbox) {
		*mbox = s_tcpip_mbox;
		s_tcpip_mbox = NULL;
		return ERR_OK;
	}
#ifdef CONFIG_OVE_ZERO_HEAP
	int i = pool_reserve(s_mbox_slots, CONFIG_OVE_NET_LWIP_SYS_MBOX_POOL);
	*mbox = NULL;
	if (i >= 0) {
		*mbox = xQueueCreateStatic(CONFIG_OVE_NET_LWIP_SYS_MBOX_DEPTH, sizeof(void *),
					   s_mbox_pool[i].storage, &s_mbox_pool[i].buf);
		pool_publish(&s_mbox_slots[i], *mbox);
	}
#else
	*mbox = xQueueCreate((UBaseType_t)size, sizeof(void *));
#endif
	return *mbox ? ERR_OK : ERR_MEM;
}

void sys_mbox_free(sys_mbox_t *mbox)
{
#ifdef CONFIG_OVE_ZERO_HEAP
	struct pool_slot *slot =
		pool_detach(s_mbox_slots, CONFIG_OVE_NET_LWIP_SYS_MBOX_POOL, *mbox);
	if (slot) {
		vQueueDelete(*mbox);
		pool_publish(slot, NULL);
	}
#else
	if (*mbox)
		vQueueDelete(*mbox);
#endif
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
	xQueueSendToBack(*mbox, &msg, portMAX_DELAY);
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
	if (xQueueSendToBack(*mbox, &msg, 0) == pdTRUE)
		return ERR_OK;
	return ERR_MEM;
}

err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg)
{
	BaseType_t wake = pdFALSE;
	if (xQueueSendToBackFromISR(*mbox, &msg, &wake) == pdTRUE) {
		portYIELD_FROM_ISR(wake);
		return ERR_OK;
	}
	return ERR_MEM;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
	void *tmp = NULL;
	TickType_t ticks = ove_lwip_wait_ticks(timeout);
	TimeOut_t start;
	vTaskSetTimeOutState(&start);
	if (xQueueReceive(*mbox, &tmp, ticks) == pdTRUE) {
		if (msg)
			*msg = tmp;
		return clock_ms(&start);
	}
	return SYS_ARCH_TIMEOUT;
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg)
{
	void *tmp = NULL;
	if (xQueueReceive(*mbox, &tmp, 0) == pdTRUE) {
		if (msg)
			*msg = tmp;
		return 0;
	}
	return SYS_MBOX_EMPTY;
}

int sys_mbox_valid(sys_mbox_t *mbox)
{
	return (*mbox != NULL) ? 1 : 0;
}

void sys_mbox_set_invalid(sys_mbox_t *mbox)
{
	*mbox = NULL;
}

/* ---------- Threads ---------- */

/* RTOS-infra threads (tcpip_thread, ...) run PRIVILEGED under the FreeRTOS MPU port
 * (the Linux personality): they use the lwIP heap + hardware, and their SDRAM stacks
 * need kernel access for exception (un)stacking. portPRIVILEGE_BIT is 0 (a no-op) on
 * the non-MPU port. */
#ifndef portPRIVILEGE_BIT
#define portPRIVILEGE_BIT 0u
#endif

/* lwIP asserts on allocation failure in mem_init and tcpip_init. Reserve
 * in that order before entering either. Free only unconsumed handles. */
static void release_reservations(void)
{
	if (s_core_mutex)
		sys_mutex_free(&s_core_mutex);
	if (s_tcpip_mbox)
		sys_mbox_free(&s_tcpip_mbox);
	if (s_mem_mutex)
		sys_mutex_free(&s_mem_mutex);
	s_core_mutex = NULL;
	s_tcpip_mbox = NULL;
	s_mem_mutex = NULL;
}

/* tcpip_init ignores the thread result. Keep its initialized resources
 * and retry only the worker, even when a different task retries up. */
static lwip_thread_fn s_tcpip_retry;

bool ove_lwip_start_tcpip(tcpip_init_done_fn done)
{
	if (s_tcpip_retry) {
		if (!sys_thread_new(TCPIP_THREAD_NAME, s_tcpip_retry, NULL, TCPIP_THREAD_STACKSIZE,
				    TCPIP_THREAD_PRIO))
			return false;
		s_tcpip_retry = NULL;
	} else {
		if (sys_mutex_new(&s_mem_mutex) != ERR_OK ||
		    sys_mbox_new(&s_tcpip_mbox, TCPIP_MBOX_SIZE) != ERR_OK ||
		    sys_mutex_new(&s_core_mutex) != ERR_OK) {
			release_reservations();
			return false;
		}
		__atomic_store_n(&s_tcpip_starter, xTaskGetCurrentTaskHandle(), __ATOMIC_RELEASE);
		tcpip_init(done, NULL);
		__atomic_store_n(&s_tcpip_starter, NULL, __ATOMIC_RELEASE);
		release_reservations();
	}
	return !s_tcpip_retry;
}

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn thread, void *arg, int stacksize,
			    int prio)
{
	TaskHandle_t task = NULL;
	const UBaseType_t uprio = (UBaseType_t)prio | portPRIVILEGE_BIT;
#ifdef CONFIG_OVE_ZERO_HEAP
	(void)stacksize;
	int i = pool_reserve(s_thread_slots, CONFIG_OVE_NET_LWIP_SYS_THREAD_POOL);
	if (i >= 0) {
		task = xTaskCreateStatic(thread, name, THREAD_STACK_WORDS, arg, uprio,
					 s_thread_pool[i].stack, &s_thread_pool[i].tcb);
		/* Successful infrastructure threads keep their slots permanently. */
		pool_publish(&s_thread_slots[i], task);
	}
#else
	xTaskCreate(thread, name, (configSTACK_DEPTH_TYPE)(stacksize / 4), arg, uprio, &task);
#endif
	if (!task && tcpip_starter() && name && strcmp(name, TCPIP_THREAD_NAME) == 0)
		s_tcpip_retry = thread;
	return task;
}

/* ---------- Critical sections ---------- */

sys_prot_t sys_arch_protect(void)
{
	taskENTER_CRITICAL();
	return 1;
}

void sys_arch_unprotect(sys_prot_t pval)
{
	(void)pval;
	taskEXIT_CRITICAL();
}

#ifdef CONFIG_OVE_ZERO_HEAP
static StaticSemaphore_t s_lwip_mutex_buf;
#endif
static SemaphoreHandle_t s_lwip_mutex;

void sys_lock_tcpip_core(void)
{
	if (!s_lwip_mutex) {
#ifdef CONFIG_OVE_ZERO_HEAP
		s_lwip_mutex = xSemaphoreCreateMutexStatic(&s_lwip_mutex_buf);
#else
		s_lwip_mutex = xSemaphoreCreateMutex();
#endif
	}
	xSemaphoreTake(s_lwip_mutex, portMAX_DELAY);
}

void sys_unlock_tcpip_core(void)
{
	xSemaphoreGive(s_lwip_mutex);
}
