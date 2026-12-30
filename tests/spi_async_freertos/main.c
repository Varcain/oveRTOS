/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "ove/hal/hal_spi.h"
#include "ove/irq.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

SPI_TypeDef ove_test_spi_peripherals[5];
static _Atomic(SPI_HandleTypeDef *) pending[5];
#ifdef OVE_ARM
#include "framework/semihosting_exit.h"
static int in_tick;
void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
	(void)task;
	(void)name;
	semihosting_exit(1);
}
#else
static _Thread_local int in_tick;
#endif
static atomic_uint notifications, closes, queue_failures, isr_pends, heartbeats, hal_depth;
static atomic_uint retry_visit;
static struct completion {
	unsigned visit;
	bool success, daemon, retired, data;
	atomic_bool ready;
} completions[5];
static int failures;
#ifdef OVE_RUST_SPI_TEST
static atomic_uint rust_done;
static size_t rust_initial_heap;
extern void rust_spi_run(void);
void rust_spi_ready(void)
{
	rust_initial_heap = xPortGetFreeHeapSize();
}
void rust_spi_finished(void)
{
	atomic_store(&rust_done, 1);
}
void rust_spi_panic(void)
{
	semihosting_exit(2);
}
static void rust_executor(void *argument)
{
	(void)argument;
	rust_spi_run();
}
#endif
static _Alignas(2) uint8_t tx[4] = {1, 2, 3, 4}, rx[5][4];

#ifndef OVE_RUST_SPI_TEST /* Rust links the real FreeRTOS provider. */
static unsigned irq_lock_depth;
static void check(int value, const char *message);
ove_irq_key_t ove_irq_lock(void)
{
	ove_irq_key_t key = 0;
	if (in_tick)
		key = (UINT64_C(1) << 63) | taskENTER_CRITICAL_FROM_ISR();
	else
		taskENTER_CRITICAL();
	++irq_lock_depth;
	return key;
}
void ove_irq_unlock(ove_irq_key_t key)
{
	--irq_lock_depth;
	if (key & (UINT64_C(1) << 63))
		taskEXIT_CRITICAL_FROM_ISR((UBaseType_t)key);
	else
		taskEXIT_CRITICAL();
}
bool ove_is_in_isr(void)
{
	return in_tick != 0;
}
#endif
int ove_gpio_set(unsigned int port, unsigned int pin, int value)
{
	(void)port;
	(void)pin;
	(void)value;
	return OVE_OK;
}
uint32_t HAL_GetTick(void)
{
	return (uint32_t)xTaskGetTickCount();
}
HAL_StatusTypeDef HAL_SPI_Init(SPI_HandleTypeDef *handle)
{
	(void)handle;
	return HAL_OK;
}
HAL_StatusTypeDef HAL_SPI_DeInit(SPI_HandleTypeDef *handle)
{
	(void)handle;
	atomic_fetch_add(&closes, 1);
	return HAL_OK;
}
HAL_StatusTypeDef HAL_SPI_TransmitReceive(SPI_HandleTypeDef *handle, uint8_t *write, uint8_t *read,
					  uint16_t words, uint32_t timeout)
{
	(void)timeout;
	size_t bytes = (size_t)words * (handle->Init.DataSize == SPI_DATASIZE_16BIT ? 2 : 1);
	if (read) {
		if (write)
			memmove(read, write, bytes);
		else
			memset(read, 0, bytes);
	}
	return HAL_OK;
}
HAL_StatusTypeDef HAL_SPI_Transmit(SPI_HandleTypeDef *h, uint8_t *p, uint16_t n, uint32_t t)
{
	return HAL_SPI_TransmitReceive(h, p, NULL, n, t);
}
HAL_StatusTypeDef HAL_SPI_Receive(SPI_HandleTypeDef *h, uint8_t *p, uint16_t n, uint32_t t)
{
	return HAL_SPI_TransmitReceive(h, NULL, p, n, t);
}
HAL_StatusTypeDef HAL_SPI_TransmitReceive_IT(SPI_HandleTypeDef *h, uint8_t *write, uint8_t *read,
					     uint16_t words)
{
	atomic_fetch_add(&hal_depth, 1);
	HAL_StatusTypeDef rc = HAL_SPI_TransmitReceive(h, write, read, words, 0);
	unsigned index = (unsigned)(h->Instance - ove_test_spi_peripherals);
	assert(index < 5);
	atomic_store(&pending[index], h);
	atomic_fetch_sub(&hal_depth, 1);
	return rc;
}
HAL_StatusTypeDef HAL_SPI_Transmit_IT(SPI_HandleTypeDef *h, uint8_t *p, uint16_t n)
{
	return HAL_SPI_TransmitReceive_IT(h, p, NULL, n);
}
HAL_StatusTypeDef HAL_SPI_Receive_IT(SPI_HandleTypeDef *h, uint8_t *p, uint16_t n)
{
	return HAL_SPI_TransmitReceive_IT(h, NULL, p, n);
}
/* Missing vectors must fail the bounded completion check. */
void SPI1_IRQHandler(void) __attribute__((weak));
void SPI2_IRQHandler(void) __attribute__((weak));
void SPI3_IRQHandler(void) __attribute__((weak));
void SPI4_IRQHandler(void) __attribute__((weak));
void SPI5_IRQHandler(void) __attribute__((weak));
static void (*const vectors[5])(void) = {SPI1_IRQHandler, SPI2_IRQHandler, SPI3_IRQHandler,
					 SPI4_IRQHandler, SPI5_IRQHandler};
static atomic_bool enabled[5], priority_set[5], cleared[5];
static unsigned current_irq;
void HAL_NVIC_SetPriority(IRQn_Type irq, uint32_t priority, uint32_t sub)
{
#ifndef OVE_RUST_SPI_TEST
	check(irq_lock_depth == 0, "SPI priority set outside ove_irq_lock");
#endif
	assert(priority == configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY && sub == 0);
	atomic_store(&priority_set[irq], true);
}
void HAL_NVIC_EnableIRQ(IRQn_Type irq)
{
	assert(atomic_load(&priority_set[irq]));
	atomic_store(&cleared[irq], false);
	atomic_store(&enabled[irq], true);
}
void HAL_NVIC_DisableIRQ(IRQn_Type irq)
{
	atomic_store(&enabled[irq], false);
}
void HAL_NVIC_ClearPendingIRQ(IRQn_Type irq)
{
	assert(!atomic_load(&enabled[irq]));
	atomic_store(&cleared[irq], true);
}
void HAL_SPI_IRQHandler(SPI_HandleTypeDef *handle)
{
	SPI_HandleTypeDef *expected = atomic_exchange(&pending[current_irq], NULL);
	assert(in_tick && expected && handle == expected);
	HAL_SPI_TxRxCpltCallback(handle);
}
void vApplicationTickHook(void)
{
	in_tick = 1;
	for (unsigned i = 0; i < 5; ++i) {
		if (atomic_load(&pending[i]) && atomic_load(&enabled[i]) && vectors[i]) {
			current_irq = i;
			vectors[i]();
		}
	}
	in_tick = 0;
}
BaseType_t __real_xTimerPendFunctionCallFromISR(PendedFunction_t, void *, uint32_t, BaseType_t *);
BaseType_t __wrap_xTimerPendFunctionCallFromISR(PendedFunction_t callback, void *context,
						uint32_t value, BaseType_t *wake)
{
	atomic_fetch_add(&isr_pends, 1);
	assert(in_tick);
	BaseType_t rc = __real_xTimerPendFunctionCallFromISR(callback, context, value, wake);
	if (rc != pdPASS)
		atomic_fetch_add(&queue_failures, 1);
	return rc;
}
BaseType_t __real_xTimerPendFunctionCall(PendedFunction_t, void *, uint32_t, TickType_t);
BaseType_t __wrap_xTimerPendFunctionCall(PendedFunction_t callback, void *context, uint32_t value,
					 TickType_t wait)
{
	return __real_xTimerPendFunctionCall(callback, context, value, wait);
}
static void check(int value, const char *message)
{
	if (!value) {
		printf("FAIL: %s\n", message);
		++failures;
	}
}
static void completed(int result, void *context)
{
	uintptr_t index = (uintptr_t)context;
	unsigned count = atomic_fetch_add(&notifications, 1);
	if (count >= 5)
		return;
	struct completion *c = &completions[count];
	c->visit = atomic_load(&retry_visit);
	c->success = result == OVE_OK;
	c->daemon = !in_tick && xTaskGetCurrentTaskHandle() == xTimerGetTimerDaemonTaskHandle();
	c->retired = atomic_load(&hal_depth) == 0;
	c->data = index < 5;
	for (size_t i = 0; c->data && i < sizeof(tx); ++i)
		c->data = tx[i] == rx[index][i];
	/* The runner may wake mid-callback. Publish only the finished slot. */
	atomic_store(&c->ready, true);
}
static void no_operation(void *context, uint32_t value)
{
	(void)context;
	(void)value;
}
static void heartbeat(TimerHandle_t timer)
{
	(void)timer;
	atomic_fetch_add(&heartbeats, 1);
}
static TimerCallbackFunction_t retry_function;
TimerHandle_t __real_xTimerCreateStatic(const char *, TickType_t, BaseType_t, void *,
					TimerCallbackFunction_t, StaticTimer_t *);
static void observe_retry(TimerHandle_t timer)
{
	atomic_fetch_add(&retry_visit, 1);
	retry_function(timer);
}
TimerHandle_t __wrap_xTimerCreateStatic(const char *name, TickType_t period, BaseType_t reload,
					void *id, TimerCallbackFunction_t callback,
					StaticTimer_t *storage)
{
	if (strcmp(name, "spi-retire") == 0) {
		retry_function = callback;
		callback = observe_retry;
	}
	return __real_xTimerCreateStatic(name, period, reload, id, callback, storage);
}
static void run_test(void *argument)
{
	(void)argument;
	check(ove_spi_async_prepare() == OVE_OK, "prestarted retirement service");
	static StaticTimer_t heartbeat_storage;
	TimerHandle_t other =
		xTimerCreateStatic("heartbeat", 3, pdTRUE, NULL, heartbeat, &heartbeat_storage);
	check(other && xTimerStart(other, 0) == pdPASS, "unrelated timer starts");
	vTaskDelay(2);
	size_t initial_heap = xPortGetFreeHeapSize();
	ove_spi_t handles[5] = {0};
	taskENTER_CRITICAL();
	for (unsigned i = 0; i < 5; ++i) {
		struct ove_spi_cfg cfg = {
			.instance = i, .word_size = i & 1 ? 16 : 8, .clock_hz = 1000000};
		int rc = ove_spi_create(&handles[i], &cfg);
		assert(rc == OVE_OK);
		rc = ove_spi_transfer_async(handles[i], NULL, tx, rx[i], sizeof(tx), completed,
					    (void *)(uintptr_t)i);
		assert(rc == OVE_OK);
	}
	unsigned queued = 0;
	while (xTimerPendFunctionCall(no_operation, NULL, 0, 0) == pdPASS)
		++queued;
	taskEXIT_CRITICAL();
	TickType_t deadline = xTaskGetTickCount() + 50;
	while (atomic_load(&isr_pends) < 5 && xTaskGetTickCount() < deadline) {
	}
	check(queued == configTIMER_QUEUE_LENGTH, "real timer queue filled");
	check(atomic_load(&isr_pends) == 5, "real tick ISR completed all native transfers");
	check(atomic_load(&queue_failures) >= 1, "real FromISR queue rejection observed");
	check(atomic_load(&notifications) == 0, "full daemon queue retains notifications");
	for (unsigned i = 0; i < 5; ++i) {
		check(vectors[i] && !atomic_load(&pending[i]), "SPI vector dispatched to HAL");
		check(!atomic_load(&enabled[i]) && atomic_load(&cleared[i]), "SPI IRQ retired");
		ove_spi_destroy(handles[i]);
	}
	check(atomic_load(&closes) == 0, "pending destroy retains native resources");
	vTaskDelay(35);
	check(atomic_load(&notifications) == 5, "periodic kernel timer recovers all notifications");
	check(atomic_load(&closes) == 5, "all pending native handles closed once");
	check(xPortGetFreeHeapSize() == initial_heap, "actual native heap fully reclaimed");
	check(atomic_load(&heartbeats) > 1, "retry batches allow unrelated timer progress");
	unsigned first_visit = 0;
	for (unsigned i = 0; i < 5; ++i) {
		const struct completion *c = &completions[i];
		if (!atomic_load(&c->ready)) {
			check(false, "completion published before deadline");
			continue;
		}
		check(c->success, "result reaches final callback");
		check(c->daemon, "actual timer-daemon task context");
		check(c->retired, "native submit/provider frame has retired");
		check(c->data, "actual bounded transfer data");
		if (i == 0)
			first_visit = c->visit;
		if (i < 4)
			check(c->visit == first_visit, "first retry drains one four-node batch");
		else
			check(first_visit > 0 && c->visit > first_visit,
			      "fifth node waits for a later real retry visit");
	}
	printf("FreeRTOS SPI retirement: failures=%d callbacks=%u queue_failures=%u retry_visits=%u heap_before=%lu heap_after=%lu\n",
	       failures, atomic_load(&notifications), atomic_load(&queue_failures),
	       atomic_load(&retry_visit), (unsigned long)initial_heap,
	       (unsigned long)xPortGetFreeHeapSize());
#ifdef OVE_ARM
#ifdef OVE_RUST_SPI_TEST
	check(xTaskCreate(rust_executor, "rust-spi", 2048, NULL, 4, NULL) == pdPASS,
	      "Rust executor task starts");
	TickType_t rust_deadline = xTaskGetTickCount() + 200;
	while (!atomic_load(&rust_done) && xTaskGetTickCount() < rust_deadline)
		vTaskDelay(1);
	check(atomic_load(&rust_done), "normal Embassy task finishes owned transfers");
	vTaskDelay(10);
	check(xPortGetFreeHeapSize() == rust_initial_heap,
	      "Rust owner/staging and canceled-operation native heap reclaimed");
	printf("ARM Rust SPI: done=%u retained_runtime_heap=%lu current_heap=%lu\n",
	       atomic_load(&rust_done), (unsigned long)rust_initial_heap,
	       (unsigned long)xPortGetFreeHeapSize());
#endif
	unsigned long remaining = uxTaskGetStackHighWaterMark(xTimerGetTimerDaemonTaskHandle());
	printf("ARM timer daemon: reserved=%lu bytes remaining=%lu bytes\n",
	       (unsigned long)configTIMER_TASK_STACK_DEPTH * sizeof(StackType_t),
	       remaining * sizeof(StackType_t));
	semihosting_exit(failures != 0);
#else
	vTaskEndScheduler();
#endif
	for (;;) {
	}
}
int main(void)
{
	assert(xTaskCreate(run_test, "spi-test", 4096, NULL, 3, NULL) == pdPASS);
	vTaskStartScheduler();
	return failures ? 1 : 0;
}
