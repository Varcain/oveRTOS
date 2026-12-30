/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/gpio.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr)                                             \
	do {                                                    \
		if (!(expr)) {                                  \
			fprintf(stderr, "Failed: %s\n", #expr); \
			exit(EXIT_FAILURE);                     \
		}                                               \
	} while (0)

extern void ove_gpio_irq_dispatch(unsigned port, unsigned pin);
extern int __real_ove_hal_gpio_irq_hw_enable(unsigned port, unsigned pin);

static pthread_barrier_t rendezvous;
static unsigned hits[2];
static int inject, fail, hold;

int __wrap_ove_hal_gpio_irq_hw_enable(unsigned port, unsigned pin)
{
	if (inject)
		ove_gpio_irq_dispatch(port, pin);
	return fail ? OVE_ERR_TIMEOUT : __real_ove_hal_gpio_irq_hw_enable(port, pin);
}

static void callback(unsigned port, unsigned pin, void *data)
{
	CHECK(port == 0 && pin < 2 && data == &hits[pin]);
	++hits[pin];
	if (pin == 0 && hold) {
		CHECK(ove_gpio_irq_unregister(port, pin) == OVE_ERR_BUSY);
		pthread_barrier_wait(&rendezvous);
		pthread_barrier_wait(&rendezvous);
	}
}

static void *deliver(void *unused)
{
	(void)unused;
	ove_gpio_irq_dispatch(0, 0);
	return NULL;
}

int main(void)
{
	pthread_t worker;
	CHECK(pthread_barrier_init(&rendezvous, NULL, 2) == 0);
	for (unsigned pin = 0; pin < 2; ++pin) {
		CHECK(ove_gpio_irq_register(0, pin, OVE_GPIO_IRQ_RISING, callback, &hits[pin]) ==
		      OVE_OK);
		CHECK(ove_gpio_irq_enable(0, pin) == OVE_OK);
	}

	hold = 1;
	CHECK(pthread_create(&worker, NULL, deliver, NULL) == 0);
	pthread_barrier_wait(&rendezvous);
	CHECK(ove_gpio_irq_disable(0, 0) == OVE_ERR_BUSY);
	CHECK(ove_gpio_irq_unregister(0, 0) == OVE_ERR_BUSY);
	CHECK(ove_gpio_irq_register(0, 0, OVE_GPIO_IRQ_BOTH, callback, NULL) ==
	      OVE_ERR_ALREADY_EXISTS);
	ove_gpio_irq_dispatch(0, 1);
	CHECK(hits[1] == 1);
	pthread_barrier_wait(&rendezvous);
	CHECK(pthread_join(worker, NULL) == 0);
	pthread_barrier_destroy(&rendezvous);
	hold = 0;
	CHECK(ove_gpio_irq_disable(0, 0) == OVE_OK);
	CHECK(ove_gpio_irq_unregister(0, 1) == OVE_OK);

	fail = 1;
	CHECK(ove_gpio_irq_enable(0, 0) == OVE_ERR_TIMEOUT);
	ove_gpio_irq_dispatch(0, 0);
	CHECK(hits[0] == 1);
	fail = 0;
	inject = 1;
	CHECK(ove_gpio_irq_enable(0, 0) == OVE_OK);
	CHECK(hits[0] == 2);
	inject = 0;
	fail = 1;
	CHECK(ove_gpio_irq_enable(0, 0) == OVE_ERR_TIMEOUT);
	ove_gpio_irq_dispatch(0, 0);
	CHECK(hits[0] == 3);
	CHECK(ove_gpio_irq_unregister(0, 0) == OVE_OK);
	return EXIT_SUCCESS;
}
