/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/eventgroup.h"
#include "ove/stream.h"
#undef NDEBUG
#include <assert.h>

static ove_eventgroup_storage_t group;
static ove_stream_storage_t stream;
static unsigned calls, replacements, depth;
static void (*on_unlock)(void);

/* Inject a competing operation just after exclusion ends, before the
 * producer can invoke the callback. No threads or native resources. */
static void unlock(void)
{
	assert(depth == 1);
	--depth;
	if (on_unlock) {
		void (*hook)(void) = on_unlock;
		on_unlock = NULL;
		hook();
	}
}

#ifdef CONFIG_OVE_RTOS_FREERTOS
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *);

void vTaskSuspendAll(void)
{
	++depth;
}
BaseType_t xTaskResumeAll(void)
{
	unlock();
	return pdFALSE;
}
EventBits_t xEventGroupSetBits(EventGroupHandle_t handle, EventBits_t bits)
{
	return bits;
}
void model_enter_critical(void)
{
	++depth;
}
void model_exit_critical(void)
{
	unlock();
}
UBaseType_t model_enter_critical_from_isr(void)
{
	++depth;
	return 7;
}
void model_exit_critical_from_isr(UBaseType_t key)
{
	assert(key == 7);
	unlock();
}
void vTaskSetTimeOutState(TimeOut_t *time)
{
}
BaseType_t xTaskCheckForTimeOut(TimeOut_t *time, TickType_t *ticks)
{
	return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem)
{
	return pdTRUE;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks)
{
	return pdFALSE;
}
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t sem, BaseType_t *wake)
{
	return pdTRUE;
}
#include "../../backends/freertos/freertos_stream.c"
#else
#include "ove/uart.h"
static ove_uart_storage_t uart = {.rx_stream = &stream};
uint32_t k_event_post(struct k_event *event, uint32_t bits)
{
	return 0;
}
uint32_t k_event_test(struct k_event *event, uint32_t mask)
{
	return 1;
}
k_spinlock_key_t k_spin_lock(struct k_spinlock *lock)
{
	assert(lock == &group.event.lock || lock == &stream.lock);
	++depth;
	return 7;
}
void k_spin_unlock(struct k_spinlock *lock, k_spinlock_key_t key)
{
	assert(key == 7);
	unlock();
}
typedef k_timeout_t k_timepoint_t;
#define K_SEM_MAX_LIMIT 65535
#define sys_timepoint_calc(t) (t)
#define sys_timepoint_expired(t) true
#define sys_timepoint_timeout(t) (t)
void k_sem_give(struct k_sem *sem)
{
}
int k_sem_take(struct k_sem *sem, k_timeout_t timeout)
{
	return -1;
}
#include "../../backends/zephyr/zephyr_stream.c"
#endif

static void original(void *data)
{
	assert(depth == 0 && data == &calls);
	++calls;
}
static void replacement(void *data)
{
	assert(depth == 0 && data == &replacements);
	++replacements;
}
static void replace_group(void)
{
	assert(ove_eventgroup_set_notify(&group, replacement, &replacements) == OVE_OK);
}
static void replace_stream(void)
{
	assert(ove_stream_set_notify(&stream, replacement, &replacements) == OVE_OK);
}
/* Task sends release the ring before the final notification snapshot. */
static void after_write(void)
{
	on_unlock = replace_stream;
}
static void group_published(void)
{
	assert(group.notify_cb == original && group.notify_ud == &calls);
}
static void stream_published(void)
{
	assert(stream.notify_cb == original && stream.notify_ud == &calls);
}
static void check_group(ove_eventbits_t (*set)(ove_eventgroup_t, ove_eventbits_t))
{
	calls = replacements = 0;
	on_unlock = group_published;
	assert(ove_eventgroup_set_notify(&group, original, &calls) == OVE_OK);
	assert(!on_unlock);
	on_unlock = replace_group;
	(void)set(&group, 1);
	assert(!on_unlock && calls == 1 && replacements == 0);
	(void)ove_eventgroup_set_bits(&group, 1);
	assert(replacements == 1);
}
static void check_stream(bool isr)
{
	unsigned char bytes[2];
	ove_ring_setup(&stream.ring, bytes, sizeof(bytes));
	stream.trigger = 1;
	calls = replacements = 0;
	on_unlock = stream_published;
	assert(ove_stream_set_notify(&stream, original, &calls) == OVE_OK);
	assert(!on_unlock);
	on_unlock = isr ? replace_stream : after_write;
	if (isr)
		assert(ove_stream_send_from_isr(&stream, "a", 1, NULL) == OVE_OK);
	else
		assert(ove_stream_send(&stream, "a", 1, 0, NULL) == OVE_OK);
	assert(!on_unlock && calls == 1 && replacements == 0);
	assert(ove_stream_send_from_isr(&stream, "b", 1, NULL) == OVE_OK);
	assert(replacements == 1);
}
#ifdef CONFIG_OVE_RTOS_ZEPHYR
static void rx_at_publication(void)
{
	ove_uart_rx_isr_push(&uart, "a", 1);
}
#endif
int main(void)
{
	check_stream(false);
	check_group(ove_eventgroup_set_bits);
	check_stream(true);
#ifdef CONFIG_OVE_RTOS_ZEPHYR
	check_group(ove_eventgroup_set_bits_from_isr);
	unsigned char byte;
	ove_ring_setup(&stream.ring, &byte, 1);
	calls = 0;
	on_unlock = rx_at_publication;
	assert(ove_uart_set_rx_notify(&uart, original, &calls) == OVE_OK);
	assert(!on_unlock && calls == 1);
#endif
}
