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
 * watchdog timer. If the countdown expires, the system will reset or
 * invoke the backend's expiry action. Allow for clock tolerance when
 * scheduling feeds.
 *
 * Select a device explicitly with @ref ove_watchdog_take in either heap
 * mode. Serialize all access to the live handle, including release.
 *
 * @note Requires @c CONFIG_OVE_WATCHDOG.
 * @{
 */

#ifndef OVE_WATCHDOG_H
#define OVE_WATCHDOG_H

#include "ove/types.h"
#include "ove_config.h"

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
 * On STM32F746 with FreeRTOS or NuttX, the IWDG accepts 1 to 32768 ms.
 * It rounds up to whole counts at the nominal 32 kHz LSI frequency.
 * Clock tolerance can make the actual period shorter or longer.
 *
 * @param[out] wdt Receives the exclusive handle on success only.
 * @param[in] id Watchdog device to claim.
 * @param[in] timeout_ms Nonzero watchdog period in milliseconds.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a null output,
 * invalid selector or out-of-range timeout, OVE_ERR_BUSY while claimed, or a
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
 * @brief Start (arm) the watchdog timer.
 *
 * Begins the countdown. Call @ref ove_watchdog_feed before it expires.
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
 * Restarts the countdown. Call periodically while the watchdog is running,
 * allowing for the shortest possible expiry time.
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
