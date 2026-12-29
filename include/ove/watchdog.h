/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file watchdog.h
 * @defgroup ove_watchdog Watchdog
 * @ingroup ove_core
 * @brief Hardware or software watchdog timer control.
 *
 * Provides a portable interface for arming, servicing, and disarming a
 * watchdog timer. If the watchdog is not fed within @p timeout_ms milliseconds
 * after being started, the system will reset (or invoke the backend's
 * expiry action).
 *
 * Select a device explicitly with @ref ove_watchdog_take in either heap
 * mode. Serialize all access to the live handle, including release.
 * The legacy init and create APIs bypass the claim and must not be mixed
 * with take on the same device.
 *
 * @note Requires @c CONFIG_OVE_WATCHDOG.
 * @{
 */

#ifndef OVE_WATCHDOG_H
#define OVE_WATCHDOG_H

#include "ove/types.h"
#include "ove_config.h"
#include "ove/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Watchdog device selector. */
typedef enum ove_watchdog_id {
	OVE_WATCHDOG_0 = 0,		       /**< Board watchdog0. */
	OVE_WATCHDOG_ID_MAX_ENUM = 0x7fffffff, /**< ABI sentinel, not a device. */
} ove_watchdog_id_t;

#ifdef CONFIG_OVE_WATCHDOG

/**
 * @brief Claim and configure a watchdog using internal static storage.
 *
 * Call @ref ove_watchdog_start separately to arm the device.
 *
 * @param[out] wdt Receives the exclusive handle on success only.
 * @param[in] id Watchdog device to claim.
 * @param[in] timeout_ms Nonzero watchdog period in milliseconds.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a null output,
 * invalid selector or zero timeout, OVE_ERR_BUSY while claimed, or a
 * backend error. Failed setup relinquishes the claim.
 */
OVE_NODISCARD int ove_watchdog_take(ove_watchdog_t *wdt, ove_watchdog_id_t id, uint32_t timeout_ms);

/**
 * @brief Release a live handle from @ref ove_watchdog_take exactly once.
 *
 * All copies become invalid. Release does not guarantee disarming the
 * device or that the hardware can be configured again. To disarm, call
 * @ref ove_watchdog_stop and check for success before releasing.
 *
 * @param[in] wdt Exclusive handle or NULL for no action.
 */
void ove_watchdog_release(ove_watchdog_t wdt);

/**
 * @brief Initialise a watchdog timer using caller-provided static storage.
 *
 * Configures the watchdog with a timeout of @p timeout_ms milliseconds.
 * Use @ref ove_watchdog_start to arm the watchdog. Reserve @p storage
 * exclusively for this handle until @ref ove_watchdog_deinit returns.
 *
 * @param[out] wdt         Receives the initialised watchdog handle.
 * @param[in]  storage     Pointer to statically-allocated watchdog storage.
 * @param[in]  timeout_ms  Watchdog timeout period in milliseconds.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WATCHDOG.
 */
OVE_NODISCARD int ove_watchdog_init(ove_watchdog_t *wdt, ove_watchdog_storage_t *storage,
				    uint32_t timeout_ms);

/**
 * @brief Deinitialise a statically-allocated watchdog timer.
 *
 * The caller may reuse the storage after return. The device may remain
 * armed. To disarm it, call @ref ove_watchdog_stop and check for success
 * before releasing the handle.
 *
 * @param[in] wdt  Watchdog handle returned by @ref ove_watchdog_init.
 * @note Requires @c CONFIG_OVE_WATCHDOG.
 */
void ove_watchdog_deinit(ove_watchdog_t wdt);

/**
 * @brief Allocate and initialise a heap-backed watchdog timer.
 *
 * Configures the watchdog with a timeout of @p timeout_ms milliseconds.
 * Use @ref ove_watchdog_start to arm the watchdog. Free the returned
 * handle with @ref ove_watchdog_destroy.
 *
 * @param[out] wdt         Receives the created watchdog handle.
 * @param[in]  timeout_ms  Watchdog timeout period in milliseconds.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WATCHDOG and @c OVE_HEAP_WATCHDOG.
 */
#ifdef OVE_HEAP_WATCHDOG
OVE_NODISCARD int ove_watchdog_create(ove_watchdog_t *wdt, uint32_t timeout_ms);

/**
 * @brief Destroy a heap-allocated watchdog timer.
 *
 * Frees the handle. The device may remain armed. To disarm it, call
 * @ref ove_watchdog_stop and check for success before freeing the handle.
 *
 * @param[in] wdt  Watchdog handle returned by @ref ove_watchdog_create.
 * @note Requires @c CONFIG_OVE_WATCHDOG and @c OVE_HEAP_WATCHDOG.
 */
void ove_watchdog_destroy(ove_watchdog_t wdt);
#endif /* OVE_HEAP_WATCHDOG */

/**
 * @brief Start (arm) the watchdog timer.
 *
 * Begins the countdown. The watchdog must be fed with @ref ove_watchdog_feed
 * at intervals shorter than the configured timeout, or the system will reset.
 * A failed start can leave the watchdog armed.
 *
 * @param[in] wdt  Watchdog handle.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WATCHDOG.
 */
OVE_NODISCARD int ove_watchdog_start(ove_watchdog_t wdt);

/**
 * @brief Stop (disarm) the watchdog timer.
 *
 * If stopping fails or is unsupported, keep the handle and continue
 * feeding the running watchdog to avoid a reset. Restart support depends
 * on the device and driver.
 *
 * @param[in] wdt  Watchdog handle.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WATCHDOG.
 */
int ove_watchdog_stop(ove_watchdog_t wdt);

/**
 * @brief Feed (pet) the watchdog to prevent a system reset.
 *
 * Resets the watchdog countdown to the configured timeout. Must be called
 * periodically while the watchdog is running, with an interval shorter than
 * the timeout configured when acquiring the handle.
 *
 * @param[in] wdt  Watchdog handle.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WATCHDOG.
 */
int ove_watchdog_feed(ove_watchdog_t wdt);

#else /* !CONFIG_OVE_WATCHDOG */

OVE_NODISCARD static inline int ove_watchdog_take(ove_watchdog_t *wdt, ove_watchdog_id_t id,
						  uint32_t timeout_ms)
{
	(void)wdt;
	(void)id;
	(void)timeout_ms;
	return OVE_ERR_NOT_SUPPORTED;
}

static inline void ove_watchdog_release(ove_watchdog_t wdt)
{
	(void)wdt;
}

/* P0-3: _init/_deinit stubs so OVE_WATCHDOG_DEFINE_STATIC links cleanly
 * when CONFIG_OVE_WATCHDOG=n. */
OVE_NODISCARD static inline int ove_watchdog_init(ove_watchdog_t *w, ove_watchdog_storage_t *s,
						  uint32_t t)
{
	(void)w;
	(void)s;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_watchdog_deinit(ove_watchdog_t w)
{
	(void)w;
}

OVE_NODISCARD static inline int ove_watchdog_create(ove_watchdog_t *w, uint32_t t)
{
	(void)w;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_watchdog_destroy(ove_watchdog_t w)
{
	(void)w;
}
OVE_NODISCARD static inline int ove_watchdog_start(ove_watchdog_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_watchdog_stop(ove_watchdog_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_watchdog_feed(ove_watchdog_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}

#endif /* CONFIG_OVE_WATCHDOG */

#ifdef __cplusplus
}
#endif

/** @} */ /* end of ove_watchdog group */

#endif /* OVE_WATCHDOG_H */
