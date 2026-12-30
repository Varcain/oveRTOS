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
 * @class Workqueue
 * @brief RAII wrapper around an oveRTOS workqueue (dedicated worker thread).
 *
 * Each queue runs one handler at a time. FreeRTOS and NuttX have 16
 * pending slots per queue and the POSIX host has 64. Delayed items reserve
 * a slot at submission. The worker takes the first ready item in submission
 * order. Zephyr uses a native queue with no fixed slot limit and enqueues
 * delayed work on expiry. Standard Zephyr builds use 64-bit timeouts.
 * While work is pending, NuttX must sample the tick counter at intervals
 * shorter than one full counter wrap.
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
	/** @brief Construct an empty owner. Call start() before binding work. */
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
	 * Exclude new bindings and other queue operations during shutdown.
	 * Each bound Work keeps the queue busy until the item closes.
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
 * Bind an empty item to one started queue. Close it before switching queues.
 * Serialize lifecycle operations and keep the queue alive through cleanup.
 * Only heap-backed items support move construction.
 */
class Work
{
      public:
	Work() noexcept = default;

	/**
	 * @brief Bind a void() function or captureless lambda to a queue.
	 * @tparam Handler Runs on the worker thread and must not throw.
	 * @param[in] queue Started queue to retain until close().
	 * @return Error::Busy if already bound, Error::BadHandle for an empty
	 *         queue, Error::InvalidParam for a null handler, or a native
	 *         initialization result. Failure leaves the owner unchanged.
	 */
	template <auto Handler, size_t S>
		requires std::convertible_to<decltype(Handler), void (*)()>
	[[nodiscard]] Result<> bind(Workqueue<S> &queue) noexcept
	{
		if (handle_)
			return std::unexpected(Error::Busy);
		if (!queue.valid())
			return std::unexpected(Error::BadHandle);
		constexpr void (*handler)() = Handler;
		if (auto fn = handler; !fn)
			return std::unexpected(Error::InvalidParam);
		auto invoke = [](ove_work_t) noexcept { handler(); };
		ove_work_t work = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
		int rc = ove_work_bind_static(&work, &storage_, queue.handle(), invoke);
#else
		int rc = ove_work_bind(&work, queue.handle(), invoke);
#endif
		if (rc == OVE_OK)
			handle_ = work;
		return from_rc(rc);
	}

	/**
	 * @brief Cancel pending work and wait for native completion.
	 * Stop submissions and exclude other callers. Use another thread that
	 * can block. An empty owner succeeds. On Error::Busy keep both owners
	 * alive and retry. Success permits rebinding.
	 */
	[[nodiscard]] Result<> close() noexcept
	{
		if (!handle_)
			return {};
#ifdef CONFIG_OVE_ZERO_HEAP
		int rc = ove_work_deinit_checked(handle_);
#else
		int rc = ove_work_free_checked(handle_);
#endif
		if (rc == OVE_OK)
			handle_ = nullptr;
		return from_rc(rc);
	}

	/** @brief Like close(), trapping on refusal even in release builds. */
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
	Work &operator=(Work &&) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Work(Work &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	Work(Work &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}
#endif

	/**
	 * @brief Submit for immediate execution from thread context.
	 * All submissions return Error::Busy for pending or running work
	 * before checking space. A full queue returns Error::QueueFull at once.
	 * @see ove_work_schedule
	 */
	[[nodiscard]] Result<> submit() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_work_schedule(handle_));
	}

	/**
	 * @brief Submit from an interrupt. Nonblocking on RTOS targets.
	 * The POSIX host simulates this call with a mutex.
	 * @return Error::Busy if pending, running or refused by Zephyr,
	 *         Error::QueueFull if full or Error::BadHandle if unbound.
	 */
	[[nodiscard]] Result<> submit_from_isr() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_work_schedule_from_isr(handle_));
	}

	/**
	 * @brief Submit from thread context with a delay in [0, UINT32_MAX] ms.
	 * The delay starts at submission. Busy and QueueFull follow submit().
	 * Keep custom Zephyr timeouts within the finite native range.
	 * @see ove_work_schedule_delayed
	 */
	[[nodiscard]] Result<> submit_delayed(std::chrono::milliseconds delay) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		if (delay.count() < 0 || delay.count() > UINT32_MAX)
			return std::unexpected(Error::InvalidParam);
		return from_rc(
			ove_work_schedule_delayed(handle_, static_cast<uint32_t>(delay.count())));
	}

	/**
	 * @brief Cancel pending work without releasing the binding.
	 * Serialize with submissions and cleanup from another thread that can
	 * block. Both success and Error::Inval indicate native completion.
	 */
	[[nodiscard]] Result<> cancel() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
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
		return handle_ && ove_work_is_pending(handle_);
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
