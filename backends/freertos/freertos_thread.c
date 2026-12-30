/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/thread.h"
#include "ove_stack_validate.h"
#include "ove_lxp_metrics.h"
#include "ove/storage.h"
#include "ove_backend_common.h"
#include "ove_freertos_priority.h"
#include "ove_ns_to_ticks.h"
#include "ove_config.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include <stdatomic.h>
#include <string.h>

#ifdef CONFIG_OVE_TRACE_STREAM
#include "ove_trace_ring.h"
#endif

/* Portable Cortex-M memory barrier.  CMSIS exposes `__DMB()` via
 * `cmsis_compiler.h`, but the QEMU MPS2-AN500 FreeRTOS test build
 * doesn't pull CMSIS in, so use the standard C11 atomic_thread_fence
 * (GCC emits `dmb sy` on ARMv7-M) for portability. */
#define OVE_DMB() atomic_thread_fence(memory_order_seq_cst)

#if configGENERATE_RUN_TIME_STATS == 1
static uint32_t runtime_percent(configRUN_TIME_COUNTER_TYPE part, configRUN_TIME_COUNTER_TYPE total)
{
	if (total == 0)
		return 0;
	while (total > UINT64_MAX / 10000u) {
		part >>= 1;
		total >>= 1;
	}
	return (uint32_t)(part * 10000u / total);
}
#endif

#ifdef CONFIG_OVE_THREAD_STATE_STATS
void ove_backend_trace_task_exited(struct ove_thread *t);
#endif

static uint32_t g_thread_generation;

static void freertos_thread_wrapper(void *param)
{
	struct ove_thread *s = (struct ove_thread *)param;
	void (*entry)(void *) = s->entry;
	void *arg = s->arg;
	/* A thread that outranks its creator runs inside xTaskCreateStatic, before the
	 * creator tags it: tag itself first, so ove_thread_get_self() works from entry. */
	vTaskSetApplicationTaskTag(NULL, (TaskHookFunction_t)s);
	entry(arg);
#ifdef CONFIG_OVE_THREAD_STATE_STATS
	ove_backend_trace_task_exited(s);
#endif
	/* Dekker-style join handshake (paired with wait_for_worker_exit()):
	 *   1. publish exited = 1
	 *   2. memory barrier so the destroyer's read of `destroyer` (below)
	 *      can't be reordered before the publish
	 *   3. read destroyer; if non-null, the destroyer is or will be
	 *      blocked on its own notification slot — wake it
	 *
	 * The barrier on this side, paired with the destroyer's
	 * publish-then-DMB-then-read of `exited`, guarantees that at least
	 * one of {worker sees destroyer, destroyer sees exited} is true.
	 * That is enough to ensure no deadlock: if worker doesn't notify
	 * (because destroyer hadn't published yet), destroyer's read of
	 * exited will see 1 and skip the blocking ulTaskNotifyTake. */
	s->exited = 1u;
	OVE_DMB();
	if (s->destroyer != NULL) {
		xTaskNotifyGive(s->destroyer);
	}
	vTaskSuspend(NULL);
}

/* ─── _init / _deinit ────────────────────────────────────────────────── */

int ove_thread_init(ove_thread_t *handle, ove_thread_storage_t *storage, const char *name,
		    ove_thread_fn entry, void *arg, ove_prio_t priority, size_t stack_size,
		    void *stack)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	configSTACK_DEPTH_TYPE stack_depth;
	if (handle == NULL || storage == NULL || entry == NULL || stack == NULL ||
	    (unsigned)priority > OVE_PRIO_MAX ||
	    !ove_freertos_stack_depth(stack, stack_size, &stack_depth)) {
		return OVE_ERR_INVALID_PARAM;
	}

	storage->entry = entry;
	storage->arg = arg;
	storage->destroyer = NULL;
	storage->exited = 0u;
	storage->stop_requested = 0;
	storage->generation = ove_thread_next_generation(&g_thread_generation);

	ove_state_track_init(&storage->st, OVE_THREAD_STATE_READY);

	/* xTaskCreateStatic returns the TCB buffer as the handle.  Store it first:
	 * a child that outranks its creator runs inside the call and may already
	 * pass its own handle to suspend/get_state, which read ->task. */
	storage->task = (TaskHandle_t)&storage->static_task;
	TaskHandle_t created = xTaskCreateStatic(freertos_thread_wrapper, name, stack_depth,
						 storage, ove_freertos_map_priority(priority),
						 (StackType_t *)stack, &storage->static_task);
	configASSERT(created == storage->task);
	(void)created;

	/* The wrapper tags itself too; this tag covers the time before the child's
	 * first run, when trace switch-in and ove_thread_list already read it. */
	vTaskSetApplicationTaskTag(storage->task, (TaskHookFunction_t)storage);
	*handle = storage;
	return OVE_OK;
}

/* Return true for a dormant task that will never enter its worker.
 * Otherwise wait for the worker to finish its entry().  Dekker-style
 * handshake (worker side in freertos_thread_wrapper):
 *
 *   1. publish destroyer = ourself
 *   2. memory barrier
 *   3. read worker's `exited` flag
 *      - 1 → worker is past its entry().  It MAY have notified us (if
 *            it observed our destroyer publish) — drain any stale
 *            notification and return.
 *      - 0 → worker is still running entry().  By the barrier rule it
 *            will observe our destroyer write and notify us when it
 *            transitions out of entry().  Block on the notification.
 *
 * Replaces the earlier xSemaphoreCreateBinaryStatic / Take-Give pair
 * (~3 µs round trip + a kernel object) with a barrier + a one-word
 * read on the typical (worker-already-done) path. */
static bool wait_for_worker_exit(ove_thread_t handle)
{
	if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
		/* Before startup vTaskDelete leaves the selected TCB unchanged.
		 * Suspend it first so FreeRTOS selects another task or clears it. */
		if (xTaskGetCurrentTaskHandle() == handle->task) {
#if configUSE_PICOLIBC_TLS
			/* Reselection installs the survivor's TLS. Preserve the raw
			 * Cortex-M thread pointer, which can still be NULL at boot. */
			extern void *__tls[];
			void *boot_tp = __tls[0];
#endif
			vTaskSuspend(handle->task);
#if configUSE_PICOLIBC_TLS
			__tls[0] = boot_tp;
#endif
		}
		return true;
	}
	handle->destroyer = xTaskGetCurrentTaskHandle();
	OVE_DMB();
	if (handle->exited) {
		(void)ulTaskNotifyTake(pdTRUE, 0);
	} else {
		(void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
	}
	return false;
}

int ove_thread_deinit(ove_thread_t handle)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	int ret = ove_check_param(handle);
	if (ret)
		return ret;

	wait_for_worker_exit(handle);
	vTaskDelete(handle->task);
	return OVE_OK;
}

/* ─── _create / _destroy ─────────────────────────────────────────────── */

#ifdef OVE_HEAP_THREAD
struct heap_thread {
	struct ove_thread base;
	void (*discard)(void *);
#if (configSTACK_ALLOCATION_FROM_SEPARATE_HEAP != 1)
	_Alignas(portBYTE_ALIGNMENT) StackType_t stack[];
#endif
};

int ove_thread_create(ove_thread_t *handle, const char *name, ove_thread_fn entry, void *arg,
		      ove_prio_t priority, size_t stack_size)
{
	return ove_thread_create_with_cleanup(handle, name, entry, arg, priority, stack_size, NULL);
}

int ove_thread_create_with_cleanup(ove_thread_t *handle, const char *name, ove_thread_fn entry,
				   void *arg, ove_prio_t priority, size_t stack_size,
				   void (*discard)(void *))
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	if (handle == NULL || entry == NULL || (unsigned)priority > OVE_PRIO_MAX)
		return OVE_ERR_INVALID_PARAM;

	configSTACK_DEPTH_TYPE stack_depth;
	if (!ove_freertos_stack_depth(NULL, stack_size, &stack_depth))
		return OVE_ERR_INVALID_PARAM;

	size_t stack_bytes = (size_t)stack_depth * sizeof(StackType_t);
#if (configSTACK_ALLOCATION_FROM_SEPARATE_HEAP == 1)
	/* Keep the wrapper/TCB bookkeeping in the general heap, but obtain the actual task stack from
	 * the port's Normal-memory stack heap.  STM32 Linux builds deliberately keep the general heap
	 * in Device-mapped SDRAM, which is not safe for exception stacking. */
	struct heap_thread *heap = OVE_BACKEND_MALLOC(sizeof(*heap));
#else
	/* Single allocation for the wrapper struct and flexible-array task stack on ports where both
	 * use the same memory attributes. */
	if (stack_bytes > SIZE_MAX - sizeof(struct heap_thread))
		return OVE_ERR_INVALID_PARAM;
	struct heap_thread *heap = OVE_BACKEND_MALLOC(sizeof(*heap) + stack_bytes);
#endif
	if (heap == NULL)
		return OVE_ERR_NO_MEMORY;

	struct ove_thread *wrapper = &heap->base;
	heap->discard = discard;
#if (configSTACK_ALLOCATION_FROM_SEPARATE_HEAP == 1)
	wrapper->stack = pvPortMallocStack(stack_bytes);
	if (wrapper->stack == NULL) {
		OVE_BACKEND_FREE(heap);
		return OVE_ERR_NO_MEMORY;
	}
	StackType_t *stack = wrapper->stack;
#else
	StackType_t *stack = heap->stack;
#endif

	wrapper->entry = entry;
	wrapper->arg = arg;
	wrapper->destroyer = NULL;
	wrapper->exited = 0u;
	wrapper->stop_requested = 0;
	wrapper->generation = ove_thread_next_generation(&g_thread_generation);

	ove_state_track_init(&wrapper->st, OVE_THREAD_STATE_READY);

	/* See ove_thread_init: the handle must be in place before the child can run. */
	wrapper->task = (TaskHandle_t)&wrapper->static_task;
	TaskHandle_t created = xTaskCreateStatic(freertos_thread_wrapper, name, stack_depth,
						 wrapper, ove_freertos_map_priority(priority),
						 stack, &wrapper->static_task);
	if (created == NULL) {
#if (configSTACK_ALLOCATION_FROM_SEPARATE_HEAP == 1)
		vPortFreeStack(wrapper->stack);
#endif
		OVE_BACKEND_FREE(heap);
		return OVE_ERR_NO_MEMORY;
	}
	configASSERT(created == wrapper->task);

	/* See ove_thread_init: covers trace and ove_thread_list before the first run. */
	vTaskSetApplicationTaskTag(wrapper->task, (TaskHookFunction_t)wrapper);
	*handle = wrapper;
	return OVE_OK;
}

int ove_thread_destroy(ove_thread_t handle)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	int ret = ove_check_param(handle);
	if (ret)
		return ret;

	struct heap_thread *heap = (struct heap_thread *)handle;
	bool dormant = wait_for_worker_exit(handle);
	vTaskDelete(handle->task);
	if (dormant && heap->discard != NULL)
		heap->discard(handle->arg);
#if (configSTACK_ALLOCATION_FROM_SEPARATE_HEAP == 1)
	vPortFreeStack(handle->stack);
#endif
	OVE_BACKEND_FREE(heap);
	return OVE_OK;
}
#endif /* OVE_HEAP_THREAD */

ove_thread_t ove_thread_get_self(void)
{
	OVE_RETURN_IF_ISR(NULL);
	/* The kernel can select a dormant task before the first context switch. */
	if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED)
		return NULL;
	return (ove_thread_t)xTaskGetApplicationTaskTag(xTaskGetCurrentTaskHandle());
}

void ove_thread_set_priority(ove_thread_t handle, ove_prio_t prio)
{
	if ((unsigned)prio > OVE_PRIO_MAX)
		return;
	TaskHandle_t task = (handle != NULL) ? handle->task : NULL;
	vTaskPrioritySet(task, ove_freertos_priority_value(prio));
}

void ove_thread_sleep_ms(uint32_t ms)
{
	OVE_RETURN_IF_ISR();
	vTaskDelay(ove_ms_to_ticks(ms));
}

void ove_thread_yield(void)
{
	taskYIELD();
}

void ove_thread_start_scheduler(void)
{
	if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
		return;
	}
	vTaskStartScheduler();
}

int ove_thread_suspend(ove_thread_t handle)
{
	if (!handle)
		return OVE_ERR_INVALID_PARAM;
	vTaskSuspend(handle->task);
	return OVE_OK;
}

int ove_thread_resume(ove_thread_t handle)
{
	if (!handle)
		return OVE_ERR_INVALID_PARAM;
	vTaskResume(handle->task);
	return OVE_OK;
}

void ove_thread_request_stop(ove_thread_t handle)
{
	if (handle)
		__atomic_store_n(&handle->stop_requested, 1, __ATOMIC_RELEASE);
}

bool ove_thread_should_stop(ove_thread_t handle)
{
	if (!handle)
		return false;
	return __atomic_load_n(&handle->stop_requested, __ATOMIC_ACQUIRE) != 0;
}

int ove_thread_get_stack_headroom(ove_thread_t handle, size_t *headroom_bytes)
{
	if (!headroom_bytes)
		return OVE_ERR_INVALID_PARAM;
	*headroom_bytes = 0;
	if (!handle || !handle->task)
		return OVE_ERR_INVALID_PARAM;

	UBaseType_t hwm = uxTaskGetStackHighWaterMark(handle->task);
	*headroom_bytes = (size_t)(hwm * sizeof(StackType_t));
	return OVE_OK;
}

size_t ove_thread_get_stack_usage(ove_thread_t handle)
{
	size_t headroom = 0;
	return ove_thread_get_stack_headroom(handle, &headroom) == OVE_OK ? headroom : 0;
}

ove_thread_state_t ove_thread_get_state(ove_thread_t handle)
{
	/* FreeRTOS has no joinable terminal task state: the wrapper publishes
	 * completion and parks itself until ove_thread_deinit() deletes the TCB.
	 * Report the portable entry-returned state instead of leaking that backend
	 * implementation detail as OVE_THREAD_STATE_SUSPENDED. */
	if (!handle)
		return OVE_THREAD_STATE_UNKNOWN;
	if (__atomic_load_n(&handle->exited, __ATOMIC_ACQUIRE) != 0u)
		return OVE_THREAD_STATE_TERMINATED;

	eTaskState state = eTaskGetState(handle->task);

	switch (state) {
	case eRunning:
		return OVE_THREAD_STATE_RUNNING;
	case eReady:
		return OVE_THREAD_STATE_READY;
	case eBlocked:
		return OVE_THREAD_STATE_BLOCKED;
	case eSuspended:
		return OVE_THREAD_STATE_SUSPENDED;
	case eDeleted:
		return OVE_THREAD_STATE_TERMINATED;
	default:
		return OVE_THREAD_STATE_UNKNOWN;
	}
}

int ove_thread_get_runtime_stats(ove_thread_t handle, struct ove_thread_stats *stats)
{
	if (!handle || !stats)
		return OVE_ERR_INVALID_PARAM;
#if (configGENERATE_RUN_TIME_STATS == 1)
	TaskStatus_t task_status;
	vTaskGetInfo(handle->task, &task_status, pdFALSE, eInvalid);

	configRUN_TIME_COUNTER_TYPE total = portGET_RUN_TIME_COUNTER_VALUE();
	stats->runtime_us = OVE_FREERTOS_RUNTIME_TO_US(task_status.ulRunTimeCounter);

	stats->cpu_percent_x100 = runtime_percent(task_status.ulRunTimeCounter, total);
	return OVE_OK;
#else
	return OVE_ERR_NOT_SUPPORTED;
#endif
}

int ove_sys_get_mem_stats(struct ove_mem_stats *stats)
{
	if (!stats)
		return OVE_ERR_INVALID_PARAM;
#if configSUPPORT_DYNAMIC_ALLOCATION
	stats->total = configTOTAL_HEAP_SIZE;
	stats->free = xPortGetFreeHeapSize();
	stats->used = stats->total - stats->free;
	stats->peak_used = stats->total - xPortGetMinimumEverFreeHeapSize();
#else
	stats->total = 0;
	stats->free = 0;
	stats->used = 0;
	stats->peak_used = 0;
#endif
	return OVE_OK;
}

#define OVE_FRT_TASK_REGISTRY_MAX 32

/* ove_thread_list() and trace descriptors share the registry maintained by
 * traceTASK_CREATE/DELETE in FreeRTOSConfig.h. The app template installs
 * these hooks with configUSE_TRACE_FACILITY. RAM-tight builds can install
 * them with OVE_FREERTOS_TASK_REGISTRY alone to avoid growing kernel objects.
 * In that case ove_thread_list() gets each task field separately. */
#if configUSE_TRACE_FACILITY || (defined(OVE_FREERTOS_TASK_REGISTRY) && OVE_FREERTOS_TASK_REGISTRY)
#define OVE_FRT_HAVE_TASK_REGISTRY 1
#else
#define OVE_FRT_HAVE_TASK_REGISTRY 0
#endif
#if OVE_FRT_HAVE_TASK_REGISTRY && !configUSE_TRACE_FACILITY &&                                \
	(!INCLUDE_uxTaskPriorityGet || !(INCLUDE_eTaskGetState || INCLUDE_xTaskAbortDelay) || \
	 !configUSE_APPLICATION_TASK_TAG)
#error "OVE_FREERTOS_TASK_REGISTRY without configUSE_TRACE_FACILITY needs INCLUDE_uxTaskPriorityGet, INCLUDE_eTaskGetState (or INCLUDE_xTaskAbortDelay) and configUSE_APPLICATION_TASK_TAG"
#endif

#if OVE_FRT_HAVE_TASK_REGISTRY
/*
 * uxTaskGetSystemState() suspends scheduling while it traverses every kernel
 * list and scans every task's untouched stack fill. On the STM32 personality
 * that took 368-532 us every 200 ms, directly creating the dispatch tail.
 *
 * FreeRTOS invokes traceTASK_CREATE/DELETE while its task-list critical section
 * is held. Maintain the handles there so both listings can take bounded
 * snapshots without scanning stacks. The registry has headroom above LXP's sixteen
 * visible kernel-thread entries so temporary service tasks do not overflow it.
 */
static TaskHandle_t g_frt_tasks[OVE_FRT_TASK_REGISTRY_MAX];
static UBaseType_t g_frt_task_count;
/* Live tasks created while the registry was full.  They stay unlisted while
 * they live, so ove_thread_list() reports QUEUE_FULL until they are gone. */
static UBaseType_t g_frt_task_untracked;

void ove_backend_freertos_task_created(void *task, const char *name)
{
	TaskHandle_t handle = (TaskHandle_t)task;

	(void)name; /* Both listings read the name from the TCB. */
	if (handle == NULL)
		return;
	for (UBaseType_t i = 0; i < g_frt_task_count; ++i)
		if (g_frt_tasks[i] == handle)
			return;
	if (g_frt_task_count >= OVE_FRT_TASK_REGISTRY_MAX) {
		++g_frt_task_untracked;
		return;
	}

	g_frt_tasks[g_frt_task_count++] = handle;
}

void ove_backend_freertos_task_deleted(void *task)
{
	TaskHandle_t handle = (TaskHandle_t)task;

	for (UBaseType_t i = 0; i < g_frt_task_count; ++i) {
		if (g_frt_tasks[i] != handle)
			continue;
		--g_frt_task_count;
		if (i != g_frt_task_count)
			g_frt_tasks[i] = g_frt_tasks[g_frt_task_count];
		g_frt_tasks[g_frt_task_count] = NULL;
		return;
	}
	/* Every created task is either in the registry or counted as untracked,
	 * so one that is not in the registry was untracked. */
	if (handle != NULL && g_frt_task_untracked > 0u)
		--g_frt_task_untracked;
}
#endif

#ifdef CONFIG_OVE_TRACE_STREAM
size_t ove_backend_trace_list_threads(struct ove_trace_thread_desc *out, size_t max)
{
#if OVE_FRT_HAVE_TASK_REGISTRY
	/* The sim pump is the sole caller and reads the names after resume. */
	static char desc_names[OVE_FRT_TASK_REGISTRY_MAX][configMAX_TASK_NAME_LEN];

	if (!out || max == 0)
		return 0;

	/* Keep the handles and wrappers live while reading their fields. */
	vTaskSuspendAll();
	size_t count = g_frt_task_count;
	if (count > max)
		count = max;
	for (size_t i = 0; i < count; ++i) {
		TaskHandle_t handle = g_frt_tasks[i];
		struct ove_thread *thread = (struct ove_thread *)xTaskGetApplicationTaskTag(handle);
		out[i].tid = (uint32_t)(thread ? (uintptr_t)thread : (uintptr_t)handle);
		out[i].generation = thread ? thread->generation : 0u;
		memcpy(desc_names[i], pcTaskGetName(handle), sizeof(desc_names[i]));
		out[i].name = desc_names[i];
	}
	(void)xTaskResumeAll();
	return count;
#else
	(void)out;
	(void)max;
	return 0;
#endif
}
#endif

#if defined(CONFIG_OVE_LINUX_RT_SCOPE)
static uint32_t g_snapshot_window_calls;
static uint32_t g_snapshot_window_max_cycles;
static uint32_t g_snapshot_total_calls;
static uint32_t g_snapshot_total_max_cycles;

static void snapshot_metrics_record(uint32_t cycles)
{
	__atomic_add_fetch(&g_snapshot_window_calls, 1u, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_snapshot_total_calls, 1u, __ATOMIC_RELAXED);

	uint32_t observed = __atomic_load_n(&g_snapshot_window_max_cycles, __ATOMIC_RELAXED);
	while (cycles > observed &&
	       !__atomic_compare_exchange_n(&g_snapshot_window_max_cycles, &observed, cycles, 1,
					    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	observed = __atomic_load_n(&g_snapshot_total_max_cycles, __ATOMIC_RELAXED);
	while (cycles > observed &&
	       !__atomic_compare_exchange_n(&g_snapshot_total_max_cycles, &observed, cycles, 1,
					    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
}

int ove_lxp_thread_snapshot_metrics_take(struct ove_lxp_thread_snapshot_metrics *window,
					 struct ove_lxp_thread_snapshot_metrics *total)
{
	if (!window || !total)
		return OVE_ERR_INVALID_PARAM;
	window->calls = __atomic_exchange_n(&g_snapshot_window_calls, 0u, __ATOMIC_ACQ_REL);
	window->max_cycles =
		__atomic_exchange_n(&g_snapshot_window_max_cycles, 0u, __ATOMIC_ACQ_REL);
	total->calls = __atomic_load_n(&g_snapshot_total_calls, __ATOMIC_ACQUIRE);
	total->max_cycles = __atomic_load_n(&g_snapshot_total_max_cycles, __ATOMIC_ACQUIRE);
	return OVE_OK;
}
#endif

#if OVE_FRT_HAVE_TASK_REGISTRY
/* The TCB fields ove_thread_list reads.  vTaskGetInfo needs
 * configUSE_TRACE_FACILITY; without it, read them one by one. */
static void frt_task_info(TaskHandle_t handle, TaskStatus_t *task)
{
#if configUSE_TRACE_FACILITY
	vTaskGetInfo(handle, task, pdFALSE, eInvalid);
#else
	task->pcTaskName = pcTaskGetName(handle);
	task->uxCurrentPriority = uxTaskPriorityGet(handle);
	task->eCurrentState = eTaskGetState(handle);
#if configGENERATE_RUN_TIME_STATS == 1
	task->ulRunTimeCounter = ulTaskGetRunTimeCounter(handle);
#endif
#endif
}
#endif

int ove_thread_list(struct ove_thread_info *out, size_t max_count, size_t *actual_count)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
#if OVE_FRT_HAVE_TASK_REGISTRY
	UBaseType_t filled;
#if configGENERATE_RUN_TIME_STATS == 1
	configRUN_TIME_COUNTER_TYPE total_runtime;
#endif
#if defined(CONFIG_OVE_LINUX_RT_SCOPE)
	uint32_t snapshot_start = DWT->CYCCNT;
#endif

	/*
	 * Task creation/deletion occurs only in task context, so suspending the
	 * scheduler makes registry handles safe without masking interrupts. Keep
	 * this interval bounded: copy scalar TCB data only and explicitly skip the
	 * linear stack-fill scan. A timer ISR can still release the scope task; it
	 * is dispatched as soon as xTaskResumeAll() runs.
	 */
	vTaskSuspendAll();
	filled = g_frt_task_count;
	if (out != NULL && filled > (UBaseType_t)max_count)
		filled = (UBaseType_t)max_count;
#if configGENERATE_RUN_TIME_STATS == 1
	total_runtime = portGET_RUN_TIME_COUNTER_VALUE();
#endif
#ifdef CONFIG_OVE_THREAD_STATE_STATS
	/* One clock read for the whole snapshot.  The transition hooks run
	 * from the scheduler, which stays suspended until every tracker has
	 * been read, so the reads below are consistent with it. */
	uint64_t stats_now = ove_state_stats_now_us();
#endif

	if (out != NULL) {
		for (UBaseType_t i = 0; i < filled; ++i) {
			TaskStatus_t task;
			TaskHandle_t handle = g_frt_tasks[i];
			struct ove_thread *wrapper =
				(struct ove_thread *)xTaskGetApplicationTaskTag(handle);

			frt_task_info(handle, &task);
			ove_name_copy(out[i].name, sizeof(out[i].name), task.pcTaskName);
			out[i].identity = (uintptr_t)handle;
			out[i].trace_id = wrapper ? (uintptr_t)wrapper : (uintptr_t)handle;
			out[i].generation = wrapper ? wrapper->generation : 0u;
			out[i].priority = (int)ove_freertos_unmap_priority(task.uxCurrentPriority);
			out[i].native_priority = (int)task.uxCurrentPriority;
			out[i].stack_size = 0u;
			out[i].stack_used = 0u;
			out[i].valid_fields = 0u;

			if (wrapper && __atomic_load_n(&wrapper->exited, __ATOMIC_ACQUIRE) != 0u) {
				out[i].state = OVE_THREAD_STATE_TERMINATED;
			} else {
				switch (task.eCurrentState) {
				case eRunning:
					out[i].state = OVE_THREAD_STATE_RUNNING;
					break;
				case eReady:
					out[i].state = OVE_THREAD_STATE_READY;
					break;
				case eBlocked:
					out[i].state = OVE_THREAD_STATE_BLOCKED;
					break;
				case eSuspended:
					out[i].state = OVE_THREAD_STATE_SUSPENDED;
					break;
				case eDeleted:
					out[i].state = OVE_THREAD_STATE_TERMINATED;
					break;
				default:
					out[i].state = OVE_THREAD_STATE_UNKNOWN;
					break;
				}
			}

			out[i].cpu_percent_x100 = 0u;
			memset(&out[i].state_times, 0, sizeof(out[i].state_times));
#if configGENERATE_RUN_TIME_STATS == 1
			out[i].cpu_percent_x100 =
				runtime_percent(task.ulRunTimeCounter, total_runtime);
			out[i].state_times.running_us =
				OVE_FREERTOS_RUNTIME_TO_US(task.ulRunTimeCounter);
			out[i].valid_fields |= OVE_THREAD_INFO_VALID_CPU_PERCENT |
					       OVE_THREAD_INFO_VALID_RUNNING_TIME;
#endif
#ifdef CONFIG_OVE_THREAD_STATE_STATS
			/* ove-created threads report all four states from their
			 * tracker, so the Threads view gets a state bar.  Kernel tasks
			 * (IDLE, Tmr Svc, ...) have no tracker and keep the run-time
			 * counter estimate above. */
			if (wrapper && __atomic_load_n(&wrapper->exited, __ATOMIC_ACQUIRE) == 0u) {
				uint64_t times[OVE_STATE_COUNT];
				ove_state_track_read(&wrapper->st, stats_now, times);
				out[i].state_times.running_us = times[OVE_THREAD_STATE_RUNNING];
				out[i].state_times.ready_us = times[OVE_THREAD_STATE_READY];
				out[i].state_times.blocked_us = times[OVE_THREAD_STATE_BLOCKED];
				out[i].state_times.suspended_us = times[OVE_THREAD_STATE_SUSPENDED];
				out[i].valid_fields |= OVE_THREAD_INFO_VALID_STATE_TIMES;
			}
#endif
		}
	}
	/* Decide while the registry is still the one listed: a task deleted once
	 * the scheduler resumes must not turn a truncated listing into OVE_OK. */
	const bool omitted = g_frt_task_untracked > 0u || g_frt_task_count > (UBaseType_t)max_count;
	(void)xTaskResumeAll();
#if defined(CONFIG_OVE_LINUX_RT_SCOPE)
	snapshot_metrics_record(DWT->CYCCNT - snapshot_start);
#endif
	if (actual_count)
		*actual_count = (size_t)filled;

	return omitted ? OVE_ERR_QUEUE_FULL : OVE_OK;
#else
	(void)out;
	(void)max_count;
	(void)actual_count;
	return OVE_ERR_NOT_SUPPORTED;
#endif /* OVE_FRT_HAVE_TASK_REGISTRY */
}
