/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/timer.h"
#include "ove/irq.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum command { STOP, REARM, DELETE_TIMER, PEND };
static enum command queue[8];
static unsigned head, tail, callbacks, late, deletes, gives, releases, takes;
enum fault {
	NONE,
	LAST_WAIT,
	FIRST_WAIT,
	DENIED,
	DAEMON,
	CREATE,
	FIRST_PEND,
	LEGACY,
	GIVE_FAIL,
	DELETE_FAIL,
	LAST_PEND
};
static enum fault fault;
static unsigned creates, queries;
static SemaphoreHandle_t active;
static bool deleting, interrupted;
static struct model_task {
	int token;
} caller, daemon;

uint32_t ove_sync_context(void)
{
	return fault == DENIED ? OVE_SYNC_CONTEXT_RESOURCE : OVE_SYNC_CONTEXT_BLOCKING;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
	return (fault == DAEMON || fault == LEGACY) ? &daemon : &caller;
}

static TaskHandle_t xTimerGetTimerDaemonTaskHandle(void)
{
	++queries;
	return &daemon;
}

static SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *buffer)
{
	++creates;
	active = fault == CREATE ? NULL : buffer;
	return active;
}

static PendedFunction_t pending;
static void *argument;
static uint32_t value;
static ove_timer_storage_t storage;

static BaseType_t enqueue(enum command cmd)
{
	if (tail == sizeof(queue) / sizeof(queue[0]))
		exit(2);
	if (cmd == DELETE_TIMER) {
		deleting = true;
		if (fault == DELETE_FAIL)
			return pdFALSE;
	}
	if (deleting && (cmd == STOP || cmd == REARM))
		++late;
	queue[tail++] = cmd;
	return pdPASS;
}

static BaseType_t xTimerPendFunctionCall(PendedFunction_t fn, void *arg, uint32_t n,
					 TickType_t wait)
{
	if (pending || wait != portMAX_DELAY)
		exit(2);
	if (fault == FIRST_PEND || (deleting && fault == LAST_PEND))
		return pdFALSE;
	pending = fn;
	argument = arg;
	value = n;
	return enqueue(PEND);
}

#define configASSERT(condition) ((void)0)
#define pvTimerGetTimerID(handle) (handle)
#define xTimerCreateStatic(name, ticks, reload, id, callback, buffer) (id)
#define xTimerDelete(handle, wait) enqueue(DELETE_TIMER)
#define xTimerStop(handle, wait) enqueue(STOP)
#define xTimerReset(handle, wait) enqueue(REARM)
#define xTimerStart(handle, wait) enqueue(REARM)

static const uint64_t first_ns = UINT64_C(5100000001), second_ns = UINT64_C(9400000002);
static bool isr, masked, preempt, refused, early_yield;
static unsigned depth, yields, accepted;
static uint64_t observed;

static void dispatch(void)
{
	if (preempt && !masked) {
		preempt = false;
		observed = ove_timer_get_period_ns(&storage);
		if (ove_timer_set_period_ns(&storage, second_ns) != OVE_OK)
			exit(1);
	}
}

void model_enter_critical(void)
{
	if (isr)
		exit(1);
	++depth;
	masked = true;
}

void model_exit_critical(void)
{
	if (!depth || !masked)
		exit(1);
	/* The outermost task exit unmasks even under a raw ISR mask. */
	if (!--depth) {
		masked = false;
		dispatch();
	}
}

static BaseType_t change_period(TimerHandle_t handle, TickType_t ticks, TickType_t wait,
				BaseType_t *wake)
{
	if (handle != &storage || wait || isr != (wake != NULL))
		exit(1);
	if (accepted == 2) {
		refused = true;
		return pdFALSE;
	}
	if (ticks != (accepted ? 9401u : 5101u))
		exit(1);
	if (wake) {
		if (*wake != pdFALSE)
			exit(1);
		*wake = pdTRUE;
	} else {
		taskENTER_CRITICAL();
	}
	/* A task send nests a critical section. An ISR send restores its
	 * incoming mask before returning to the interrupted setter. */
	preempt = ++accepted == 1;
	if (wake)
		dispatch();
	else
		taskEXIT_CRITICAL();
	return pdPASS;
}

static void yield_from_isr(BaseType_t wake)
{
	if (!isr || masked || wake != pdTRUE)
		exit(1);
	if (ove_timer_get_period_ns(&storage) != (accepted == 1 ? first_ns : second_ns))
		early_yield = true;
	++yields;
}

#undef portYIELD_FROM_ISR
#define portYIELD_FROM_ISR(wake) yield_from_isr(wake)
#define xTimerChangePeriod(handle, ticks, wait) change_period(handle, ticks, wait, NULL)
#define xTimerChangePeriodFromISR(handle, ticks, wake) change_period(handle, ticks, 0, wake)

static _Noreturn void stopped(void)
{
	bool expected = (fault == LEGACY && !creates && queries == 1) ||
			(fault == GIVE_FAIL && gives == 1 && !deleting) ||
			(fault == DELETE_FAIL && gives == 1 && deleting && tail == 3) ||
			(fault == LAST_PEND && gives == 1 && deleting && tail == 4);
	exit(expected && !releases ? 0 : 1);
}

#define __builtin_trap() stopped()
#include OVE_TIMER_BACKEND_SOURCE
#undef __builtin_trap

UBaseType_t model_enter_critical_from_isr(void)
{
	UBaseType_t previous = masked;
	masked = true;
	return previous;
}

void model_exit_critical_from_isr(UBaseType_t mask)
{
	if (!masked)
		exit(1);
	masked = mask;
	dispatch();
}

BaseType_t xPortIsInsideInterrupt(void)
{
	return isr;
}

static void callback(ove_timer_t timer, void *data)
{
	if (++callbacks == 1 && (ove_timer_stop(timer) || ove_timer_reset(timer)))
		exit(2);
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t sem)
{
	if (sem != active)
		exit(1);
	++gives;
	return fault == GIVE_FAIL ? pdFALSE : pdTRUE;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t wait)
{
	if (sem != active || ++takes > 5 || wait != portMAX_DELAY)
		exit(2);
	if (fault == (deleting ? LAST_WAIT : FIRST_WAIT) && !interrupted) {
		interrupted = true;
		return pdFALSE;
	}
	/* An already executing callback resumes before the daemon drains its
	 * FIFO. A reset can expire immediately when that command is processed. */
	if (!callbacks)
		freertos_timer_callback(storage.handle);
	while (head < tail) {
		switch (queue[head++]) {
		case STOP:
			break;
		case REARM:
			freertos_timer_callback(storage.handle);
			break;
		case DELETE_TIMER:
			++deletes;
			break;
		case PEND:
			pending(argument, value);
			if (gives != (deleting ? 2u : 1u) || storage.callback)
				exit(1);
			pending = NULL;
			argument = NULL;
			return pdTRUE;
		}
	}
	exit(2);
}

void vSemaphoreDelete(SemaphoreHandle_t sem)
{
	if (sem != active || pending || head != tail)
		exit(1);
	active = NULL;
	++releases;
}

static int period(bool from_isr)
{
	ove_timer_t timer;
	if (ove_timer_init_ns(&timer, &storage, callback, NULL, 1000000, 1))
		return 2;
	isr = from_isr;
	int result = ove_timer_set_period_ns(timer, first_ns);
	uint64_t current = ove_timer_get_period_ns(timer);
	printf("result=%d accepted=%u observed=%llu current=%llu yields=%u\n", result, accepted,
	       (unsigned long long)observed, (unsigned long long)current, yields);
	if (result || accepted != 2 || observed != first_ns || current != second_ns || masked ||
	    depth || refused || early_yield || yields != (isr ? 2u : 0u))
		return 1;
	return ove_timer_set_period_ns(timer, first_ns) != OVE_ERR_TIMEOUT || !refused ||
	       ove_timer_get_period_ns(timer) != second_ns || masked || depth ||
	       yields != (isr ? 2u : 0u);
}

static int retire(enum fault trial)
{
	ove_timer_t timer;
	if (ove_timer_init_ns(&timer, &storage, callback, NULL, 1000000, 1))
		return 2;
	fault = trial;
	if (trial >= DENIED && trial <= FIRST_PEND) {
		if (ove_timer_deinit_checked(timer) != OVE_ERR_BUSY ||
		    storage.callback != callback || head || tail || pending || takes ||
		    creates != (trial >= CREATE) || releases != (trial == FIRST_PEND) ||
		    queries != (trial != DENIED))
			return 1;
		fault = NONE;
		creates = releases = 0;
	}
	ove_timer_deinit(timer);
	/* Never invoke a borrowed function after the owning stack frame exits. */
	printf("late=%u queued=%u pending=%d callbacks=%u deletes=%u gives=%u releases=%u\n", late,
	       tail - head, pending != NULL, callbacks, deletes, gives, releases);
	return trial >= LEGACY || late || head != tail || pending || callbacks != 1 ||
	       deletes != 1 || gives != 2 || creates != 1 || releases != 1 ||
	       interrupted != (trial == FIRST_WAIT || trial == LAST_WAIT);
}

int main(int argc, char **argv)
{
	if (argc != 2 || ove_timer_deinit_checked(NULL) != OVE_ERR_INVALID_PARAM)
		return 2;
	ove_timer_deinit(NULL);
	if (!strcmp(argv[1], "period_task"))
		return period(false);
	if (!strcmp(argv[1], "period_isr"))
		return period(true);
	if (!strcmp(argv[1], "legacy"))
		return retire(LEGACY);
	if (!strcmp(argv[1], "give_fail"))
		return retire(GIVE_FAIL);
	if (!strcmp(argv[1], "delete_fail"))
		return retire(DELETE_FAIL);
	if (!strcmp(argv[1], "pend_fail"))
		return retire(LAST_PEND);
	if (!strcmp(argv[1], "interrupted"))
		return retire(LAST_WAIT);
	if (!strcmp(argv[1], "rearm"))
		return retire(NONE);
	if (strcmp(argv[1], "reuse"))
		return 2;
	for (enum fault trial = FIRST_WAIT; trial <= FIRST_PEND; ++trial) {
		head = tail = callbacks = late = deletes = gives = releases = takes = 0;
		creates = queries = 0;
		deleting = interrupted = false;
		if (retire(trial))
			return 1;
	}
	return 0;
}
