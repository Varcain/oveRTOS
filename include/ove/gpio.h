/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_GPIO_H
#define OVE_GPIO_H

/**
 * @file gpio.h
 * @defgroup ove_gpio GPIO
 * @brief General-purpose I/O pin control.
 *
 * Provides pin configuration, digital read/write, and interrupt
 * registration for GPIO ports and pins.
 *
 * @note Requires @c CONFIG_OVE_GPIO.  When the option is disabled every
 *       function is replaced by a no-op stub that returns
 *       @c OVE_ERR_NOT_SUPPORTED.
 * @{
 */

#include "ove/types.h"
#include "ove_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief GPIO pin direction and drive mode.
 */
typedef enum {
	OVE_GPIO_MODE_INPUT = 0,     /**< High-impedance digital input. */
	OVE_GPIO_MODE_OUTPUT_PP = 1, /**< Push-pull digital output. */
	OVE_GPIO_MODE_OUTPUT_OD = 2, /**< Open-drain digital output. */
	/** Not a value; forces a 4-byte enum. */
	OVE_GPIO_MODE_MAX_ENUM = 0x7fffffff,
} ove_gpio_mode_t;

/**
 * @brief GPIO interrupt trigger edge selection.
 */
typedef enum {
	OVE_GPIO_IRQ_RISING = 0x01,  /**< Trigger on rising edge only. */
	OVE_GPIO_IRQ_FALLING = 0x02, /**< Trigger on falling edge only. */
	OVE_GPIO_IRQ_BOTH = 0x03,    /**< Trigger on both edges. */
	/** Not a value; forces a 4-byte enum. */
	OVE_GPIO_IRQ_MODE_MAX_ENUM = 0x7fffffff,
} ove_gpio_irq_mode_t;

/**
 * @brief GPIO interrupt callback type.
 *
 * Called when the configured edge is detected.
 *
 * Called in interrupt context, from the GPIO interrupt handler, on every
 * engine (the host test backend calls it from the thread that injects the
 * edge).  Keep it short and non-blocking, using only @c _from_isr APIs.
 * Keep the callback and its data valid until successful unregister.
 * Manage registrations from thread context. Concurrent lifecycle calls
 * can return @c OVE_ERR_BUSY even for different pins. Disable and unregister
 * also return @c OVE_ERR_BUSY if a callback is in flight. Retry after it
 * returns. Success guarantees no active callback or further delivery
 * until enabled again.
 *
 * @param[in] port      GPIO port index that generated the interrupt.
 * @param[in] pin       GPIO pin index that generated the interrupt.
 * @param[in] user_data Opaque pointer supplied at registration time.
 */
typedef void (*ove_gpio_irq_cb)(unsigned int port, unsigned int pin, void *user_data);

#ifdef CONFIG_OVE_GPIO

/**
 * @brief Configure the direction and drive mode of a GPIO pin.
 *
 * @param[in] port  GPIO port index (0-based).
 * @param[in] pin   GPIO pin index within the port (0-based).
 * @param[in] mode  Desired pin mode (@c ove_gpio_mode_t).
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_gpio_configure(unsigned int port, unsigned int pin, ove_gpio_mode_t mode);

/**
 * @brief Set the output level of a GPIO pin.
 *
 * The pin must have been configured as an output (@c OVE_GPIO_MODE_OUTPUT_PP
 * or @c OVE_GPIO_MODE_OUTPUT_OD) before calling this function.
 *
 * @param[in] port  GPIO port index.
 * @param[in] pin   GPIO pin index within the port.
 * @param[in] value Non-zero to drive the pin high, zero to drive it low.
 * @return OVE_OK on success, negative error code on failure.
 */
int ove_gpio_set(unsigned int port, unsigned int pin, int value);

/**
 * @brief Read the current logical level of a GPIO pin.
 *
 * @param[in] port  GPIO port index.
 * @param[in] pin   GPIO pin index within the port.
 * @return 1 if the pin is high, 0 if low, negative error code on failure.
 */
OVE_NODISCARD int ove_gpio_get(unsigned int port, unsigned int pin);

/**
 * @brief Register an interrupt callback for a GPIO pin.
 *
 * The interrupt is registered but not enabled; call ove_gpio_irq_enable()
 * to arm it.
 *
 * On most STM32 parts (the STM32F7 among them) one EXTI line serves pin N of
 * every port, so only one port at a time can have an interrupt on a given
 * pin number: the backends refuse the other ports with @c OVE_ERR_BUSY until
 * that pin is unregistered.
 *
 * @param[in] port      GPIO port index.
 * @param[in] pin       GPIO pin index within the port.
 * @param[in] mode      Edge(s) that should trigger the interrupt.
 * @param[in] callback  Function called when the interrupt fires; must not be NULL.
 * @param[in] user_data Opaque pointer forwarded to @p callback.
 * @return OVE_OK on success, OVE_ERR_ALREADY_EXISTS if this pin is already
 *         registered, OVE_ERR_BUSY if its interrupt line is held by the same
 *         pin of another port or another GPIO IRQ operation is in progress,
 *         or another negative error code on failure.
 */
OVE_NODISCARD int ove_gpio_irq_register(unsigned int port, unsigned int pin,
					ove_gpio_irq_mode_t mode, ove_gpio_irq_cb callback,
					void *user_data);

/** @cond INTERNAL */
/* Binding helper. Run prepare(user_data) after claiming a fresh slot and
 * before enabling delivery. Failed rollback retains the slot and returns
 * the cleanup error. */
OVE_NODISCARD int ove_gpio_irq_arm(unsigned int port, unsigned int pin, ove_gpio_irq_mode_t mode,
				   ove_gpio_irq_cb callback, void *user_data,
				   void (*prepare)(void *));
/** @endcond */

/**
 * @brief Enable a previously registered GPIO interrupt.
 *
 * A callback can start before this returns, even on failure. Failure
 * restores the previous software delivery state.
 *
 * @param[in] port  GPIO port index.
 * @param[in] pin   GPIO pin index within the port.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for an out-of-range
 *         @p port or @p pin, OVE_ERR_NOT_FOUND if the pin has no
 *         registration, OVE_ERR_BUSY on contention, or another backend error.
 */
int ove_gpio_irq_enable(unsigned int port, unsigned int pin);

/**
 * @brief Disable a previously enabled GPIO interrupt without unregistering it.
 *
 * The callback and trigger edge are retained; call ove_gpio_irq_enable()
 * to re-arm.
 *
 * @param[in] port  GPIO port index.
 * @param[in] pin   GPIO pin index within the port.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for an out-of-range
 *         @p port or @p pin, OVE_ERR_NOT_FOUND if the pin has no
 *         registration, OVE_ERR_BUSY on contention, or another backend error.
 */
int ove_gpio_irq_disable(unsigned int port, unsigned int pin);

/**
 * @brief Unregister a GPIO interrupt, freeing its slot.
 *
 * Disables the line and releases the registration so the (port, pin) can be
 * registered again with a different callback/edge.  The inverse of
 * ove_gpio_irq_register(). On failure keep callback data alive and retry.
 *
 * @param[in] port  GPIO port index.
 * @param[in] pin   GPIO pin index within the port.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for an out-of-range
 *         @p port or @p pin, OVE_ERR_NOT_FOUND if the pin has no
 *         registration, OVE_ERR_BUSY on contention, or another backend error.
 */
int ove_gpio_irq_unregister(unsigned int port, unsigned int pin);

#else /* !CONFIG_OVE_GPIO */

OVE_NODISCARD static inline int ove_gpio_configure(unsigned int port, unsigned int pin,
						   ove_gpio_mode_t mode)
{
	(void)port;
	(void)pin;
	(void)mode;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_gpio_set(unsigned int port, unsigned int pin, int value)
{
	(void)port;
	(void)pin;
	(void)value;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_gpio_get(unsigned int port, unsigned int pin)
{
	(void)port;
	(void)pin;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_gpio_irq_register(unsigned int port, unsigned int pin,
						      ove_gpio_irq_mode_t mode,
						      ove_gpio_irq_cb callback, void *user_data)
{
	(void)port;
	(void)pin;
	(void)mode;
	(void)callback;
	(void)user_data;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_gpio_irq_enable(unsigned int port, unsigned int pin)
{
	(void)port;
	(void)pin;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_gpio_irq_disable(unsigned int port, unsigned int pin)
{
	(void)port;
	(void)pin;
	return OVE_ERR_NOT_SUPPORTED;
}

#endif /* CONFIG_OVE_GPIO */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* OVE_GPIO_H */
