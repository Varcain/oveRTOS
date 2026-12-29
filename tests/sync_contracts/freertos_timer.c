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
#define xTimerChangePeriod(handle, ticks, wait) enqueue(REARM)
#define xTimerChangePeriodFromISR(handle, ticks, wake) enqueue(REARM)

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
	return 0;
}

void model_exit_critical_from_isr(UBaseType_t mask)
{
}

BaseType_t xPortIsInsideInterrupt(void)
{
	return pdFALSE;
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
