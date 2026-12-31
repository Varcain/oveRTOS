/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file thread.h
 * @defgroup ove_thread Thread management
 * @brief Create, configure, and query RTOS threads across all supported backends.
 *
 * Two allocation strategies are available:
 *  - @c _create() / @c _destroy() — heap-allocated (storage + stack).
 *    Available only when @c OVE_HEAP_THREAD is defined (i.e.
 *    @c CONFIG_OVE_ZERO_HEAP is not set).
 *  - @c _init() / @c _deinit() — caller-supplied storage and stack buffer.
 *    Available in both modes.  See @c OVE_THREAD_DEFINE_STATIC for a
 *    one-step static helper.
 *
 * After FreeRTOS scheduler startup, ove_thread_destroy() and
 * ove_thread_deinit() may consume notifications pending or received
 * during the join in the caller's default notification slot (index 0).
 * @{
 */

#ifndef OVE_THREAD_H
#define OVE_THREAD_H

#include "ove/types.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Thread entry-point function prototype.
 *
 * Runs on the new thread; ove_thread_get_self() returns its handle from the
 * first statement. Returning ends the thread. On FreeRTOS, teardown
 * before scheduler startup deletes a dormant thread without calling entry.
 *
 * A thread created before the scheduler runs, such as one from
 * @c OVE_THREAD_DEFINE_STATIC, starts at ove_run() on FreeRTOS, but on NuttX,
 * Zephyr and the host test backend it can start right away, before
 * ove_main() has set anything up.
 *
 * @param[in] arg  Caller-supplied context pointer passed at creation time.
 */
typedef void (*ove_thread_fn)(void *arg);

/**
 * @brief Thread execution state as reported by the active backend.
 */
typedef enum {
	OVE_THREAD_STATE_RUNNING = 0, /**< @brief Currently executing on the CPU. */
	OVE_THREAD_STATE_READY,	      /**< @brief Ready to run, waiting for the CPU. */
	OVE_THREAD_STATE_BLOCKED,     /**< @brief Blocked on a synchronisation object or delay. */
	OVE_THREAD_STATE_SUSPENDED,   /**< @brief Explicitly suspended via ove_thread_suspend(). */
	OVE_THREAD_STATE_TERMINATED,  /**< @brief Entry function has returned; not yet destroyed. */
	OVE_THREAD_STATE_UNKNOWN,     /**< @brief State could not be determined. */
	/** Not a value; forces a 4-byte enum. */
	OVE_THREAD_STATE_MAX_ENUM = 0x7fffffff,
} ove_thread_state_t;

/**
 * @brief Per-thread runtime statistics snapshot.
 */
struct ove_thread_stats {
	uint64_t runtime_us; /**< @brief Total CPU time consumed by this thread in microseconds. */
	uint32_t cpu_percent_x100; /**< @brief CPU utilisation in hundredths of a percent (e.g. 1250 = 12.50 %). */
};

/**
 * @brief Portable thread priority, on a scale from 0 to @ref OVE_PRIO_MAX.
 *
 * Higher values represent higher scheduling priority. The named levels are
 * anchors on the scale; any value in between is a valid priority too, and
 * @ref OVE_PRIO_ABOVE / @ref OVE_PRIO_BELOW derive one from an anchor. Every
 * backend maps each of the 32 values to a distinct native priority, so the
 * order between any two values holds on every RTOS.
 */
typedef enum {
	OVE_PRIO_IDLE = 0, /**< @brief Lowest priority; runs only when no other thread is ready. */
	OVE_PRIO_LOW = 4,  /**< @brief Low priority background work. */
	OVE_PRIO_BELOW_NORMAL = 8,  /**< @brief Below-normal priority. */
	OVE_PRIO_NORMAL = 12,	    /**< @brief Default application priority. */
	OVE_PRIO_ABOVE_NORMAL = 16, /**< @brief Above-normal priority. */
	OVE_PRIO_HIGH = 20,	    /**< @brief High priority; prefer for time-sensitive tasks. */
	OVE_PRIO_REALTIME = 24,	    /**< @brief Real-time priority; use with care. */
	OVE_PRIO_CRITICAL = 31, /**< @brief Highest priority; reserved for critical system tasks. */
	/** Not a value; forces a 4-byte enum. */
	OVE_PRIO_MAX_ENUM = 0x7fffffff,
} ove_prio_t;

/** @brief Highest valid priority; thread and workqueue calls reject larger values. */
#define OVE_PRIO_MAX OVE_PRIO_CRITICAL

/**
 * @brief The priority @p n steps above @p prio, clamped to @ref OVE_PRIO_MAX.
 *
 * A constant expression when both arguments are; evaluates them more than once.
 */
#define OVE_PRIO_ABOVE(prio, n)                                                 \
	((ove_prio_t)((unsigned)(prio) + (unsigned)(n) > (unsigned)OVE_PRIO_MAX \
			      ? (unsigned)OVE_PRIO_MAX                          \
			      : (unsigned)(prio) + (unsigned)(n)))

/**
 * @brief The priority @p n steps below @p prio, clamped to @ref OVE_PRIO_IDLE.
 *
 * A constant expression when both arguments are; evaluates them more than once.
 */
#define OVE_PRIO_BELOW(prio, n) \
	((ove_prio_t)((unsigned)(n) > (unsigned)(prio) ? 0u : (unsigned)(prio) - (unsigned)(n)))

#include "ove/storage.h"

/**
 * @brief Initialise a thread using caller-supplied static storage and stack.
 *
 * The caller provides a backend @p storage object and a @p stack buffer of
 * @p stack_size bytes. NuttX also allocates native task and group resources.
 * A reported setup error leaves @p handle unchanged.
 *
 * @param[out] handle      Receives the opaque thread handle on success.
 * @param[in]  storage     Pointer to statically allocated backend storage.
 *                         Must remain valid for the lifetime of the thread.
 * @param[in]  name        Human-readable thread name.  May be truncated.
 *                         NuttX and Zephyr (for tracing) and the host
 *                         test backend (for listing) keep this pointer
 *                         rather than a copy, so the string must outlive
 *                         the thread: a literal or a static buffer.
 * @param[in]  entry       Thread entry-point function.  Must not be NULL.
 * @param[in]  arg         Opaque argument forwarded to @p entry.  May be NULL.
 * @param[in]  priority    Scheduling priority, at most @ref OVE_PRIO_MAX
 *                         (larger values return OVE_ERR_INVALID_PARAM).
 * @param[in]  stack_size  At least 512 bytes. Size for the actual workload.
 * @param[in]  stack       Pointer to caller-allocated stack buffer.  Must be
 *                         8-byte aligned (ARM AAPCS).  Use the
 *                         @c OVE_THREAD_STACK_DEFINE_ family of helpers in
 *                         @c include/ove/storage.h.
 * @return OVE_OK on success, or a negative error code on failure.
 * @note Returns OVE_ERR_WOULD_BLOCK from an ISR.
 *
 * @see ove_thread_deinit, ove_thread_create
 */
OVE_NODISCARD int ove_thread_init(ove_thread_t *handle, ove_thread_storage_t *storage,
				  const char *name, ove_thread_fn entry, void *arg,
				  ove_prio_t priority, size_t stack_size, void *stack);

/**
 * @brief Join and release a thread created with ove_thread_init().
 *
 * Before FreeRTOS scheduler startup, deletes the task without running entry.
 * Otherwise waits for entry to return, then releases backend resources.
 * This function neither requests cooperative stop nor forcibly
 * terminates the worker.  Signal a cooperative worker with
 * ove_thread_request_stop() before calling it.  The static storage supplied at
 * init time is not freed. On supported single-core NuttX ports, deinit waits
 * until the kernel releases the task ID and the stack can be reused.
 * Coordinate initiating calls with destruction. A completed deinit
 * invalidates the handle.
 *
 * @param[in] handle  Handle returned by ove_thread_init().
 * @return OVE_OK on success, or a negative error code on failure.
 * @note Returns OVE_ERR_WOULD_BLOCK from an ISR or when joining the calling
 * thread. In either case the handle remains valid for cleanup by another thread.
 *
 * @see ove_thread_init
 */
int ove_thread_deinit(ove_thread_t handle);

/* _create / _destroy — heap-gated */
#ifdef OVE_HEAP_THREAD

/**
 * @brief Allocate and start a heap-backed thread.
 *
 * Both the backend storage and the stack are allocated from the RTOS heap.
 * If destroyed before FreeRTOS scheduler startup, the argument receives
 * no cleanup. Use ove_thread_create_with_cleanup() to release it then.
 *
 * @note Requires @c OVE_HEAP_THREAD.  In zero-heap mode this function is
 *       not declared; use @c ove_thread_init() or
 *       @c OVE_THREAD_DEFINE_STATIC() instead.
 *
 * @param[out] handle      Receives the opaque thread handle on success.
 * @param[in]  name        Human-readable thread name.  May be truncated.
 *                         NuttX and Zephyr (for tracing) and the host
 *                         test backend (for listing) keep this pointer
 *                         rather than a copy, so the string must outlive
 *                         the thread: a literal or a static buffer.
 * @param[in]  entry       Thread entry-point function.  Must not be NULL.
 * @param[in]  arg         Opaque argument forwarded to @p entry.  May be NULL.
 * @param[in]  priority    Scheduling priority, at most @ref OVE_PRIO_MAX
 *                         (larger values return OVE_ERR_INVALID_PARAM).
 * @param[in]  stack_size  Bytes requested. Zero selects the backend default.
 * @return OVE_OK on success, or a negative error code on failure.
 * @note Returns OVE_ERR_WOULD_BLOCK from an ISR.
 *
 * @see ove_thread_destroy
 */
OVE_NODISCARD int ove_thread_create(ove_thread_t *handle, const char *name, ove_thread_fn entry,
				    void *arg, ove_prio_t priority, size_t stack_size);

/**
 * @brief Create a heap thread with optional cleanup for an unused argument.
 *
 * Same requirements as ove_thread_create(). On success, entry may consume
 * the argument even before creation returns. Once entry runs, discard
 * never runs. On FreeRTOS, ove_thread_destroy() called before scheduler
 * startup deletes the dormant task and calls a non-NULL discard exactly
 * once with the original argument, even when the argument is NULL.
 * Cleanup runs synchronously in the destroyer's context. It must be safe
 * before scheduler startup and must not access the handle being destroyed.
 * A stop request alone never invokes discard.
 *
 * @param[out] handle      Receives the thread handle on success.
 * @param[in]  name        Thread name. Must outlive the thread.
 * @param[in]  entry       Thread entry function. Must not be NULL.
 * @param[in]  arg         Argument for entry or discard. May be NULL.
 * @param[in]  priority    Scheduling priority up to OVE_PRIO_MAX.
 * @param[in]  stack_size  Requested bytes, or zero for the backend default.
 * @param[in]  discard     Cleanup function, or NULL for ove_thread_create() behavior.
 * @return OVE_OK on success or a negative error code, including
 *         OVE_ERR_WOULD_BLOCK from an ISR. On failure neither callback runs,
 *         the output is unchanged and the caller retains the argument.
 */
OVE_NODISCARD int ove_thread_create_with_cleanup(ove_thread_t *handle, const char *name,
						 ove_thread_fn entry, void *arg,
						 ove_prio_t priority, size_t stack_size,
						 void (*discard)(void *));

/**
 * @brief Join and free a heap-backed thread.
 *
 * @note Requires @c OVE_HEAP_THREAD.
 *
 * Before FreeRTOS scheduler startup, deletes the task without running entry
 * and calls any discard function supplied to ove_thread_create_with_cleanup().
 * Otherwise waits for entry to return. It does not request stop or forcibly
 * terminate the worker.  Call ove_thread_request_stop() first when the entry
 * follows the cooperative stop contract.
 *
 * @param[in] handle  Handle from ove_thread_create() or ove_thread_create_with_cleanup().
 * @return OVE_OK on success, or a negative error code on failure.
 * @note Returns OVE_ERR_WOULD_BLOCK from an ISR or when joining the calling
 * thread. In either case the handle remains valid for cleanup by another thread.
 *
 * @see ove_thread_create
 */
int ove_thread_destroy(ove_thread_t handle);

#endif /* OVE_HEAP_THREAD */

/**
 * @brief Return the handle of the currently executing thread.
 *
 * Valid from the first statement of any oveRTOS thread entry,
 * even when the new thread preempts its creator before creation returns.
 *
 * Returns NULL in an ISR and on FreeRTOS before the scheduler starts,
 * even if the kernel has already selected a task to run.
 *
 * @return Handle of the calling thread, or NULL on a thread oveRTOS did not
 *         create (the startup or main thread, idle, RTOS service threads,
 *         and native pthread workers). Native workers do not inherit the
 *         creating oveRTOS thread's identity.
 */
ove_thread_t ove_thread_get_self(void);

/**
 * @brief Change the scheduling priority of a thread.
 *
 * Call from a running task. The POSIX host records the requested priority
 * for ove_thread_list() and leaves OS scheduling unchanged. On that host,
 * NULL has no effect when the caller was created outside oveRTOS.
 *
 * @param[in] handle  Thread to modify, or NULL for the calling thread.
 * @param[in] prio    New priority, at most @ref OVE_PRIO_MAX; a larger value
 *                    leaves the priority unchanged.
 */
void ove_thread_set_priority(ove_thread_t handle, ove_prio_t prio);

/**
 * @brief Block the calling thread for at least @p ms milliseconds.
 *
 * @param[in] ms  Minimum sleep duration in milliseconds.  A value of 0
 *                yields the CPU for one scheduler tick.
 * @note Returns immediately from an ISR.
 */
void ove_thread_sleep_ms(uint32_t ms);

/**
 * @brief Voluntarily yield the CPU to another ready thread of equal or higher priority.
 *
 * Has no effect if no other eligible thread is ready to run.
 */
void ove_thread_yield(void);

/**
 * @brief Start the RTOS scheduler.
 *
 * Must be called after all threads and resources have been created.
 * Typically called indirectly through ove_run().  Does not return on
 * most platforms.
 *
 * Call from application startup, not a thread entry or native pthread worker.
 * NuttX ignores calls from those workers.
 *
 * @see ove_run
 */
void ove_thread_start_scheduler(void);

/**
 * @brief Suspend a thread, preventing it from being scheduled.
 *
 * The thread remains suspended until ove_thread_resume() is called.
 * On the host test backend, external requests are asynchronous. Resume
 * or teardown can cancel a request before signal delivery.
 *
 * Call from thread context on FreeRTOS and the host test backend.
 * Zephyr also allows calls from an ISR. On SMP, an ISR may spin until a
 * target running on another CPU halts.
 *
 * NuttX returns OVE_ERR_NOT_SUPPORTED for a non-NULL handle and never
 * reports OVE_THREAD_STATE_SUSPENDED.
 *
 * @param[in] handle  Thread to suspend.  May be the calling thread itself.
 * @retval OVE_OK The request was handled.
 * @retval OVE_ERR_INVALID_PARAM The handle is NULL.
 * @retval OVE_ERR_BUSY A host wake is still in progress.
 * @retval OVE_ERR_NOT_SUPPORTED The backend does not support suspension.
 *
 * @see ove_thread_resume
 */
int ove_thread_suspend(ove_thread_t handle);

/**
 * @brief Resume a previously suspended thread.
 *
 * Call from thread context on FreeRTOS and the host test backend.
 * Zephyr also allows calls from an ISR.
 *
 * NuttX returns OVE_ERR_NOT_SUPPORTED for a non-NULL handle.
 *
 * @param[in] handle  Thread to resume.  Must have been suspended with
 *                    ove_thread_suspend().
 * @retval OVE_OK The request was handled.
 * @retval OVE_ERR_INVALID_PARAM The handle is NULL.
 * @retval OVE_ERR_BUSY A host wake is still in progress.
 * @retval OVE_ERR_NOT_SUPPORTED The backend does not support suspension.
 *
 * @see ove_thread_suspend
 */
int ove_thread_resume(ove_thread_t handle);

/**
 * @brief Cooperatively request that a thread stop running.
 *
 * Sets a per-thread sticky flag.  The worker must poll
 * @ref ove_thread_should_stop and return in response; the substrate does not
 * forcibly terminate it.  Safe from an ISR, another thread, or the worker
 * itself.
 *
 * @param[in] handle  Thread to signal.
 *
 * @see ove_thread_should_stop
 */
void ove_thread_request_stop(ove_thread_t handle);

/**
 * @brief Check whether the calling (or specified) thread has been asked to stop.
 *
 * Returns @c true if @ref ove_thread_request_stop was called for @p handle.
 * The flag is sticky: once set it stays set for the thread's lifetime.
 *
 * Workers should poll this in their main loop:
 * @code
 *   while (!ove_thread_should_stop(ove_thread_get_self())) {
 *       do_work();
 *   }
 * @endcode
 *
 * Safe to call from any context.
 *
 * @param[in] handle  Thread to inspect.
 * @return @c true if a stop has been requested, @c false otherwise.
 *
 * @see ove_thread_request_stop
 */
bool ove_thread_should_stop(ove_thread_t handle);

/**
 * @brief Query the minimum free stack observed for a thread.
 *
 * The returned headroom is the portion of the stack that remained unused at
 * the thread's deepest recorded stack usage.  A successful result of zero is
 * therefore distinct from a backend which cannot measure stack usage.
 *
 * @param[in]  handle         Thread to inspect. Must still be valid.
 * @param[out] headroom_bytes Receives the minimum free stack in bytes.
 * @return OVE_OK on success, OVE_ERR_NOT_SUPPORTED when stack profiling is
 *         unavailable, or OVE_ERR_INVALID_PARAM for an invalid argument.
 *
 * @see ove_thread_get_stack_usage
 */
OVE_NODISCARD int ove_thread_get_stack_headroom(ove_thread_t handle, size_t *headroom_bytes);

/**
 * @brief Query the minimum FREE stack a thread has ever had (its high-water usage margin).
 *
 * Despite the name, this returns the stack still UNUSED at the deepest point reached — the
 * remaining headroom — computed from the untouched fill pattern (FreeRTOS
 * uxTaskGetStackHighWaterMark; Zephyr sentinel scan). For bytes USED, subtract this from the
 * stack size. All backends agree on this free-not-used meaning; only the historical name says
 * "usage".
 *
 * @param[in] handle  Thread to inspect.
 * This compatibility API cannot distinguish unsupported profiling from a
 * genuinely exhausted stack. New code should use
 * @ref ove_thread_get_stack_headroom instead.
 *
 * @return Bytes of stack still free at the historical peak usage, or 0 on
 *         error or when the backend does not support stack profiling.
 */
size_t ove_thread_get_stack_usage(ove_thread_t handle);

/**
 * @brief Query the current execution state of a thread.
 *
 * @param[in] handle  Thread to inspect.
 * @return One of the @c OVE_THREAD_STATE_* values; @c OVE_THREAD_STATE_UNKNOWN
 *         for a NULL @p handle.
 */
ove_thread_state_t ove_thread_get_state(ove_thread_t handle);

/**
 * @brief Retrieve runtime statistics for a thread.
 *
 * Populates @p stats with the total CPU time and utilisation percentage
 * since the scheduler started.
 *
 * Runtime accounting exists on FreeRTOS with @c configGENERATE_RUN_TIME_STATS
 * and on Zephyr with @c CONFIG_THREAD_RUNTIME_STATS; NuttX and the host test
 * backend always return @c OVE_ERR_NOT_SUPPORTED.
 *
 * @param[in]  handle  Thread to inspect.
 * @param[out] stats   Pointer to a caller-allocated structure that will
 *                     receive the statistics.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if @p handle or
 *         @p stats is NULL, @c OVE_ERR_NOT_SUPPORTED if the backend does not
 *         provide runtime accounting.
 */
OVE_NODISCARD int ove_thread_get_runtime_stats(ove_thread_t handle, struct ove_thread_stats *stats);

/* ── System memory statistics ──────────────────────────────── */

/**
 * @brief System heap statistics.
 */
struct ove_mem_stats {
	size_t total;	  /**< Total heap size in bytes. */
	size_t free;	  /**< Current free heap in bytes. */
	size_t used;	  /**< Current used heap in bytes. */
	size_t peak_used; /**< High-water-mark usage in bytes. */
};

/**
 * @brief Query system heap statistics.
 *
 * @param[out] stats Caller-allocated structure to receive stats.
 * @return OVE_OK on success, OVE_ERR_NOT_SUPPORTED if unavailable.
 */
OVE_NODISCARD int ove_sys_get_mem_stats(struct ove_mem_stats *stats);

/* ── Thread enumeration ────────────────────────────────────── */

/**
 * @brief Cumulative time per thread state (microseconds).
 *
 * Which fields are filled is reported by the OVE_THREAD_INFO_VALID_*_TIME
 * flags: all four for threads tracked under CONFIG_OVE_THREAD_STATE_STATS,
 * otherwise at most the kernel's running-time estimate. The host test
 * backend clears all four flags and counters from the first actual
 * suspension through thread exit.
 */
struct ove_thread_state_times {
	uint64_t running_us;   /**< Time in RUNNING state. */
	uint64_t ready_us;     /**< Time in READY state. */
	uint64_t blocked_us;   /**< Time in BLOCKED state. */
	uint64_t suspended_us; /**< Time in SUSPENDED state. */
};

/** @name Optional fields populated by @ref ove_thread_list
 * @{ */
#define OVE_THREAD_INFO_VALID_STACK_USED (1u << 0)
#define OVE_THREAD_INFO_VALID_STACK_SIZE (1u << 1)
#define OVE_THREAD_INFO_VALID_CPU_PERCENT (1u << 2)
#define OVE_THREAD_INFO_VALID_RUNNING_TIME (1u << 3)
#define OVE_THREAD_INFO_VALID_READY_TIME (1u << 4)
#define OVE_THREAD_INFO_VALID_BLOCKED_TIME (1u << 5)
#define OVE_THREAD_INFO_VALID_SUSPENDED_TIME (1u << 6)
#define OVE_THREAD_INFO_VALID_STATE_TIMES                                        \
	(OVE_THREAD_INFO_VALID_RUNNING_TIME | OVE_THREAD_INFO_VALID_READY_TIME | \
	 OVE_THREAD_INFO_VALID_BLOCKED_TIME | OVE_THREAD_INFO_VALID_SUSPENDED_TIME)
/** @} */

/** @brief Size of @c ove_thread_info.name, terminating NUL included. */
#define OVE_THREAD_NAME_MAX 32

/**
 * @brief Snapshot of a single thread's info.
 *
 * @c priority maps the thread's native priority back onto the ove scale: a
 * thread created at an ove priority reports that priority. A native priority
 * no ove priority maps to (an RTOS service thread, say) reports the highest ove
 * priority at or below it, clamped to the scale; @c native_priority keeps the
 * value as the RTOS sees it.
 */
struct ove_thread_info {
	uintptr_t identity;	  /**< Opaque native identity; equality only. */
	ove_thread_state_t state; /**< Execution state. */
	int priority;	   /**< Priority on the ove scale, 0..OVE_PRIO_MAX (see ove_prio_t). */
	size_t stack_used; /**< Stack high-water mark; valid when its flag is set. */
	size_t stack_size; /**< Total stack allocation; valid when its flag is set. */
	uint32_t cpu_percent_x100; /**< CPU usage in 0.01% units (e.g. 1250 = 12.50%). */
	uint32_t valid_fields;	   /**< Bitwise OR of @c OVE_THREAD_INFO_VALID_* flags. */
	int native_priority;	   /**< The backend's own priority value for the thread. */
	/** Lane generation: a new value for every thread start, so a new thread
	 *  on reused storage is told apart from the old one. Zero for kernel threads,
	 *  Zephyr ove threads that have yet to run, and NuttX tasks without a state tracker. */
	uint32_t generation;
	uintptr_t trace_id; /**< The thread's tid in trace records, descriptors
			     *   and profiler samples; equality only. */
	struct ove_thread_state_times state_times; /**< Per-state cumulative time. */
	/** Thread name, copied and NUL-terminated (truncated if longer). */
	char name[OVE_THREAD_NAME_MAX];
};

/**
 * @brief Test whether all requested optional snapshot fields are valid.
 */
static inline bool ove_thread_info_has(const struct ove_thread_info *info, uint32_t fields)
{
	return info != NULL && (info->valid_fields & fields) == fields;
}

/**
 * @brief List all threads in the system.
 *
 * @param[out] out          Array to fill with thread info.
 * @param[in]  max_count    Maximum entries in @p out.
 * @param[out] actual_count Number of entries written (may be NULL).
 * Optional metrics are valid only when their corresponding
 * @c OVE_THREAD_INFO_VALID_* bit is set. Their stored zero value is otherwise
 * just deterministic initialization, not a measurement.
 *
 * How many threads can be listed depends on the engine.  FreeRTOS lists the
 * tasks in a 32-entry registry kept by the @c traceTASK_CREATE and
 * @c traceTASK_DELETE hooks, which its FreeRTOSConfig.h installs along with
 * @c configUSE_TRACE_FACILITY, or with @c OVE_FREERTOS_TASK_REGISTRY set to
 * 1 plus @c INCLUDE_uxTaskPriorityGet, @c INCLUDE_eTaskGetState and
 * @c configUSE_APPLICATION_TASK_TAG (otherwise @c OVE_ERR_NOT_SUPPORTED); NuttX, Zephyr and the host test backend have
 * no limit.  @c OVE_ERR_QUEUE_FULL means this call left a live thread out;
 * on FreeRTOS that includes a task created while the registry was full,
 * which stays unlisted while it lives.  A thread NuttX has no run-time
 * accounting slot for is still listed, with its running-time bit clear
 * unless it has a state tracker.
 *
 * @return OVE_OK on success, OVE_ERR_QUEUE_FULL if entries were omitted,
 *         or OVE_ERR_NOT_SUPPORTED if enumeration is unavailable.
 * @note Returns OVE_ERR_WOULD_BLOCK from an ISR.
 */
OVE_NODISCARD int ove_thread_list(struct ove_thread_info *out, size_t max_count,
				  size_t *actual_count);

#ifdef __cplusplus
}
#endif

#endif /* OVE_THREAD_H */

/** @} */
