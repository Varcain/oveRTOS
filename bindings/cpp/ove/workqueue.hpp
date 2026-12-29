/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file workqueue.hpp
 * @brief Deferred work queue and work items with RAII lifecycle
 */

#pragma once

#ifdef CONFIG_OVE_WORKQUEUE

#include <ove/workqueue.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

namespace ove
{

/**
 * @brief Concept satisfied by any callable convertible to `ove_work_fn`.
 *
 * Used to constrain the handler template parameter of `Work`.
 *
 * @tparam F The callable type to check.
 */
template <typename F>
concept WorkHandler = std::convertible_to<F, ove_work_fn>;

/**
 * @class Workqueue
 * @brief RAII wrapper around an oveRTOS workqueue (dedicated worker thread).
 *
 * A workqueue owns a worker thread that executes `Work` items submitted to
 * it.  Items are processed serially in FIFO order.
 *
 * @tparam StackSize Stack size in bytes for the worker thread. Use at least 512
 *                   bytes in zero-heap mode and size for the actual workload.
 *
 * @note Only heap-backed queues support move construction. Neither mode
 * supports copying or move assignment. Serialize lifecycle operations.
 */
template <size_t StackSize = 0> class Workqueue
{
      public:
	/** @brief Construct an empty owner. Call start() before submitting work. */
	Workqueue() noexcept
		requires(StackSize > 0)
	= default;

	/**
	 * @brief Start the worker on an empty queue.
	 * @param[in] name Human-readable name for the worker thread.
	 * @param[in] prio Priority of the worker thread.
	 * @return Success, Error::Busy if already started, or a startup error.
	 *         Failed startup leaves an empty owner ready for another attempt.
	 */
	[[nodiscard]] Result<> start(const char *name, ove_prio_t prio) noexcept
	{
		if (handle_)
			return std::unexpected(Error::Busy);
		ove_workqueue_t queue = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
		int rc = ove_workqueue_init(&queue, &storage_, name, prio, StackSize, stack_);
#else
		int rc = ove_workqueue_create(&queue, name, prio, StackSize);
#endif
		if (rc == OVE_OK)
			handle_ = queue;
		return from_rc(rc);
	}

	/**
	 * @brief Stop the worker and release the queue. An empty owner succeeds.
	 *
	 * Stop submissions, exclude other queue operations and destroy every
	 * bound or submitted item first. Legacy unbound items cannot be checked.
	 * Call from a different thread that can block.
	 *
	 * @return Success permits restart. On Error::Busy the queue stays live.
	 *         Keep this owner alive and retry after resolving the refusal.
	 */
	[[nodiscard]] Result<> close() noexcept
	{
		if (!handle_)
			return {};
#ifdef CONFIG_OVE_ZERO_HEAP
		int rc = ove_workqueue_deinit_checked(handle_);
#else
		int rc = ove_workqueue_destroy_checked(handle_);
#endif
		if (rc == OVE_OK)
			handle_ = nullptr;
		return from_rc(rc);
	}

	/**
	 * @brief Release a live queue with the same requirements as close().
	 * Refusal or native shutdown failure traps even in release builds.
	 */
	~Workqueue() noexcept
	{
		if (!handle_)
			return;
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_workqueue_deinit(handle_);
#else
		ove_workqueue_destroy(handle_);
#endif
	}

	Workqueue(const Workqueue &) = delete;
	Workqueue &operator=(const Workqueue &) = delete;
	Workqueue &operator=(Workqueue &&) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Workqueue(Workqueue &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	Workqueue(Workqueue &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}
#endif

	/**
	 * @brief Returns `true` if the underlying kernel handle is non-null.
	 * @return `true` when the workqueue was successfully initialised.
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS workqueue handle.
	 * @return The opaque `ove_workqueue_t` handle.
	 */
	ove_workqueue_t handle() const
	{
		return handle_;
	}

      private:
	ove_workqueue_t handle_ = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_workqueue_storage_t storage_ = {};
	OVE_THREAD_STACK_MEMBER_(stack_, StackSize > 0 ? StackSize : 1);
#endif
};

/**
 * @class Work
 * @brief RAII wrapper representing a single deferred work item.
 *
 * A `Work` item encapsulates a handler function and can be submitted to a
 * `Workqueue` for asynchronous or delayed execution.  The same `Work` object
 * must not be submitted while it is already pending or running.
 *
 * @note Not copyable.  Move-only when heap allocation is enabled.
 */
class Work
{
      public:
	/**
	 * @brief Constructs a work item with the given handler function.
	 * @tparam F Handler type satisfying `WorkHandler`.
	 * @param[in] handler Function pointer called when the work item is executed.
	 *
	 * Asserts at startup if initialisation fails.
	 */
	template <typename F>
	explicit Work(F handler)
		requires WorkHandler<F>
	{
#ifdef CONFIG_OVE_ZERO_HEAP
		int err = ove_work_init_static(&handle_, &storage_, handler);
#else
		int err = ove_work_init(&handle_, handler);
#endif
		OVE_STATIC_INIT_ASSERT(err == OVE_OK);
	}

	/**
	 * @brief Destroys the work item after synchronously draining it.
	 */
	~Work() noexcept
	{
		if (!handle_)
			return;
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_work_deinit(handle_);
#else
		ove_work_free(handle_);
#endif
	}

	Work(const Work &) = delete;
	Work &operator=(const Work &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Work(Work &&) = delete;
	Work &operator=(Work &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	Work(Work &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 * @return Reference to this object.
	 */
	Work &operator=(Work &&other) noexcept
	{
		if (this != &other) {
			if (handle_)
				ove_work_free(handle_);
			handle_ = other.handle_;
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Submits the work item to a workqueue for immediate execution.
	 *
	 * Call from thread context: it is not ISR-safe on FreeRTOS or NuttX (from an
	 * interrupt use submit_from_isr()).  On a full queue FreeRTOS fails at once
	 * and NuttX waits; see @ref ove_work_submit.
	 *
	 * @tparam S Stack size of the target workqueue.
	 * @param[in] wq The workqueue to submit this work item to.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	template <size_t S> [[nodiscard]] Result<void> submit(Workqueue<S> &wq) noexcept
	{
		return from_rc(ove_work_submit(wq.handle(), handle_));
	}

	/**
	 * @brief Submits the work item for immediate execution from an interrupt.
	 *
	 * Never waits: an item already pending or running fails with
	 * Error::Busy, a queue with no room with Error::QueueFull (Zephyr's cannot
	 * fill); see @ref ove_work_submit_from_isr.
	 *
	 * @tparam S Stack size of the target workqueue.
	 * @param[in] wq The workqueue to submit this work item to.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	template <size_t S> [[nodiscard]] Result<void> submit_from_isr(Workqueue<S> &wq) noexcept
	{
		return from_rc(ove_work_submit_from_isr(wq.handle(), handle_));
	}

	/**
	 * @brief Submits the work item to a workqueue with a delay.
	 *
	 * Call from thread context: it is not ISR-safe on FreeRTOS or NuttX.  Not
	 * guaranteed today: FreeRTOS drops the item if the queue is full when
	 * the delay expires, and NuttX sleeps the delay on the worker after
	 * dequeue; see @ref ove_work_submit_delayed.
	 *
	 * @tparam S Stack size of the target workqueue.
	 * @param[in] wq       The workqueue to submit this work item to.
	 * @param[in] delay_ms Delay in milliseconds before the item is executed.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	template <size_t S>
	[[nodiscard]] Result<void> submit_delayed(Workqueue<S> &wq, uint32_t delay_ms) noexcept
	{
		return from_rc(ove_work_submit_delayed(wq.handle(), handle_, delay_ms));
	}

	/**
	 * @brief Attempts to cancel a pending work item.
	 *
	 * If the item is already running, cancellation may not be possible.
	 *
	 * @return Empty `Result<void>` if cancelled; `unexpected`
	 *         @ref Error on failure.
	 */
	[[nodiscard]] Result<void> cancel() noexcept
	{
		return from_rc(ove_work_cancel(handle_));
	}

	/**
	 * @brief Whether the item is queued or delayed and has not started.
	 *
	 * A snapshot; `false` while the handler runs, when a submit still fails
	 * with Error::Busy.  See @ref ove_work_is_pending.
	 * @return `true` while queued or delayed.
	 */
	bool is_pending() const
	{
		return ove_work_is_pending(handle_);
	}

	/**
	 * @brief Returns `true` if the underlying kernel handle is non-null.
	 * @return `true` when the work item was successfully initialised.
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS work handle.
	 * @return The opaque `ove_work_t` handle.
	 */
	ove_work_t handle() const
	{
		return handle_;
	}

      private:
	ove_work_t handle_ = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_work_storage_t storage_ = {};
#endif
};

} /* namespace ove */

#endif /* CONFIG_OVE_WORKQUEUE */
