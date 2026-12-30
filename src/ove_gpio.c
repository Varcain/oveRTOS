/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove_config.h"
#include "ove/gpio.h"
#include "ove/hal/hal_gpio.h"
#include "board_desc.h"
#include <stdatomic.h>

#define GPIO_IRQ_MAX 8

/* The upper half identifies the enabled line (zero closes dispatch).
 * The lower half counts callbacks that may still use the entry. */
#define IRQ_COUNT_MASK 0xffffU
_Static_assert(OVE_GPIO_PORT_COUNT *OVE_GPIO_PINS_PER_PORT <= 0xffffU,
	       "GPIO line must fit in the dispatch word");

struct gpio_irq_entry {
	ove_gpio_irq_cb callback;
	void *user_data;
	unsigned int line;
	atomic_uint dispatch;
};

static struct gpio_irq_entry irq_table[GPIO_IRQ_MAX];
/* Serialize task-side scans and HAL calls without masking interrupts. */
static atomic_flag irq_busy = ATOMIC_FLAG_INIT;

static unsigned int irq_line(unsigned int port, unsigned int pin)
{
	return (port * OVE_GPIO_PINS_PER_PORT + pin + 1U) << 16;
}

static struct gpio_irq_entry *find_irq(unsigned int line)
{
	for (unsigned int i = 0; i < GPIO_IRQ_MAX; i++) {
		if (irq_table[i].line == line)
			return &irq_table[i];
	}
	return NULL;
}

static int validate_port_pin(unsigned int port, unsigned int pin)
{
	if (port >= OVE_GPIO_PORT_COUNT || pin >= OVE_GPIO_PINS_PER_PORT) {
		return OVE_ERR_INVALID_PARAM;
	}
	return OVE_OK;
}

int ove_gpio_configure(unsigned int port, unsigned int pin, ove_gpio_mode_t mode)
{
	if (validate_port_pin(port, pin) != OVE_OK) {
		return OVE_ERR_INVALID_PARAM;
	}
	return ove_hal_gpio_configure(port, pin, mode);
}

int ove_gpio_set(unsigned int port, unsigned int pin, int value)
{
	if (validate_port_pin(port, pin) != OVE_OK) {
		return OVE_ERR_INVALID_PARAM;
	}
	return ove_hal_gpio_set(port, pin, value);
}

int ove_gpio_get(unsigned int port, unsigned int pin)
{
	if (validate_port_pin(port, pin) != OVE_OK) {
		return OVE_ERR_INVALID_PARAM;
	}
	return ove_hal_gpio_get(port, pin);
}

static int register_irq(unsigned int port, unsigned int pin, ove_gpio_irq_mode_t mode,
			ove_gpio_irq_cb callback, void *user_data)
{
	unsigned int line = irq_line(port, pin);
	if (find_irq(line))
		return OVE_ERR_ALREADY_EXISTS;
	struct gpio_irq_entry *entry = find_irq(0);
	if (!entry)
		return OVE_ERR_NO_MEMORY;

	int ret = ove_hal_gpio_irq_hw_register(port, pin, mode);
	if (ret == OVE_OK) {
		entry->line = line;
		entry->callback = callback;
		entry->user_data = user_data;
	}
	return ret;
}

enum irq_action { IRQ_ENABLE, IRQ_DISABLE, IRQ_UNREGISTER };

static int update_irq(unsigned int port, unsigned int pin, enum irq_action action)
{
	struct gpio_irq_entry *entry = find_irq(irq_line(port, pin));
	if (!entry)
		return OVE_ERR_NOT_FOUND;

	if (action == IRQ_ENABLE) {
		/* An edge can arrive before the HAL returns. Preserve reservations
		 * even if we have to close dispatch again on failure. */
		unsigned int old = atomic_fetch_or_explicit(&entry->dispatch, entry->line,
							    memory_order_release);
		int ret = ove_hal_gpio_irq_hw_enable(port, pin);
		if (ret != OVE_OK && !(old & ~IRQ_COUNT_MASK))
			atomic_fetch_and_explicit(&entry->dispatch, IRQ_COUNT_MASK,
						  memory_order_relaxed);
		return ret;
	}

	/* Close admission and acquire the last callback's release before reuse. */
	if (atomic_fetch_and_explicit(&entry->dispatch, IRQ_COUNT_MASK, memory_order_acquire) &
	    IRQ_COUNT_MASK)
		return OVE_ERR_BUSY;
	if (action == IRQ_DISABLE)
		return ove_hal_gpio_irq_hw_disable(port, pin);

	int ret = ove_hal_gpio_irq_hw_unregister(port, pin);
	if (ret == OVE_OK)
		entry->line = 0;
	return ret;
}

static int setup_irq(unsigned int port, unsigned int pin, ove_gpio_irq_mode_t mode,
		     ove_gpio_irq_cb callback, void *user_data, void (*prepare)(void *))
{
	if (validate_port_pin(port, pin) != OVE_OK || callback == NULL ||
	    (mode != OVE_GPIO_IRQ_RISING && mode != OVE_GPIO_IRQ_FALLING &&
	     mode != OVE_GPIO_IRQ_BOTH)) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (atomic_flag_test_and_set_explicit(&irq_busy, memory_order_acquire))
		return OVE_ERR_BUSY;
	int ret = register_irq(port, pin, mode, callback, user_data);
	/* Keep the same owner through enable and any rollback. */
	if (ret == OVE_OK && prepare) {
		prepare(user_data);
		ret = update_irq(port, pin, IRQ_ENABLE);
		if (ret != OVE_OK) {
			int cleanup = update_irq(port, pin, IRQ_UNREGISTER);
			if (cleanup != OVE_OK)
				ret = cleanup;
		}
	}
	atomic_flag_clear_explicit(&irq_busy, memory_order_release);
	return ret;
}

int ove_gpio_irq_register(unsigned int port, unsigned int pin, ove_gpio_irq_mode_t mode,
			  ove_gpio_irq_cb callback, void *user_data)
{
	return setup_irq(port, pin, mode, callback, user_data, NULL);
}

int ove_gpio_irq_arm(unsigned int port, unsigned int pin, ove_gpio_irq_mode_t mode,
		     ove_gpio_irq_cb callback, void *user_data, void (*prepare)(void *))
{
	if (!prepare)
		return OVE_ERR_INVALID_PARAM;
	return setup_irq(port, pin, mode, callback, user_data, prepare);
}

static int change_irq(unsigned int port, unsigned int pin, enum irq_action action)
{
	if (validate_port_pin(port, pin) != OVE_OK)
		return OVE_ERR_INVALID_PARAM;
	if (atomic_flag_test_and_set_explicit(&irq_busy, memory_order_acquire))
		return OVE_ERR_BUSY;
	int ret = update_irq(port, pin, action);
	atomic_flag_clear_explicit(&irq_busy, memory_order_release);
	return ret;
}

int ove_gpio_irq_enable(unsigned int port, unsigned int pin)
{
	return change_irq(port, pin, IRQ_ENABLE);
}

int ove_gpio_irq_disable(unsigned int port, unsigned int pin)
{
	return change_irq(port, pin, IRQ_DISABLE);
}

int ove_gpio_irq_unregister(unsigned int port, unsigned int pin)
{
	return change_irq(port, pin, IRQ_UNREGISTER);
}

/* Called by backend HAL when a GPIO interrupt fires */
void ove_gpio_irq_dispatch(unsigned int port, unsigned int pin)
{
	if (validate_port_pin(port, pin) != OVE_OK)
		return;
	unsigned int line = irq_line(port, pin);
	for (unsigned int i = 0; i < GPIO_IRQ_MAX; i++) {
		struct gpio_irq_entry *entry = &irq_table[i];
		unsigned int state = atomic_load_explicit(&entry->dispatch, memory_order_relaxed);
		/* Match and reserve together. A reused slot can only deliver to
		 * the callback published for this line at reservation time. */
		while ((state & ~IRQ_COUNT_MASK) == line) {
			if ((state & IRQ_COUNT_MASK) == IRQ_COUNT_MASK)
				return;
			if (atomic_compare_exchange_weak_explicit(&entry->dispatch, &state,
								  state + 1, memory_order_acquire,
								  memory_order_relaxed)) {
				entry->callback(port, pin, entry->user_data);
				atomic_fetch_sub_explicit(&entry->dispatch, 1,
							  memory_order_release);
				return;
			}
		}
	}
}
