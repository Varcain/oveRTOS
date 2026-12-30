/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/uart.h"
#include <zephyr/drivers/uart.h>
#include <stdio.h>
#include <stdlib.h>

static int failures, configured, refuse, enables, disables, enabled, updates, ready, reads,
	remaining;
static uart_irq_callback_user_data_t callback;
static void *context;
static uint8_t sent;

static void check(int condition, const char *name)
{
	if (!condition) {
		++failures;
		printf("FAIL: %s\n", name);
	}
}

static int configure(const struct device *dev, const struct uart_config *cfg)
{
	++configured;
	return refuse ? -ENOTSUP : 0;
}

static void set_callback(const struct device *dev, uart_irq_callback_user_data_t cb, void *data)
{
	callback = cb;
	context = data;
}

static void enable(const struct device *dev)
{
	++enables;
	enabled = 1;
}

static void disable(const struct device *dev)
{
	++disables;
	enabled = 0;
}

static int update(const struct device *dev)
{
	/* Bound even a callback that keeps updating on a stuck interrupt. */
	return ++updates < 4;
}

static int pending(const struct device *dev)
{
	return 1;
}

static int rx_ready(const struct device *dev)
{
	return ready;
}

static int fifo_read(const struct device *dev, uint8_t *data, int size)
{
	++reads;
	if (!remaining)
		return 0;
	*data = remaining--;
	return 1;
}

static void poll_out(const struct device *dev, unsigned char byte)
{
	sent = byte;
	callback(dev, context);
}

static const struct uart_driver_api api = {
	.configure = configure,
	.irq_callback_set = set_callback,
	.irq_rx_enable = enable,
	.irq_rx_disable = disable,
	.irq_update = update,
	.irq_is_pending = pending,
	.irq_rx_ready = rx_ready,
	.fifo_read = fifo_read,
	.poll_out = poll_out,
};
static const struct uart_driver_api incomplete = {
	.configure = configure,
	.irq_rx_enable = enable,
	.irq_rx_disable = disable,
};
#define PORT(label, driver) \
	DEVICE_DT_DEFINE(DT_NODELABEL(label), NULL, NULL, NULL, NULL, POST_KERNEL, 80, &driver)
PORT(usart1, incomplete);
PORT(usart2, api);
PORT(usart3, api);

#ifdef OVE_HEAP_UART
#define close_port ove_uart_destroy
#else
#define close_port ove_uart_deinit
#endif
static int open_port(ove_uart_t *uart, unsigned instance, unsigned bits)
{
	struct ove_uart_cfg cfg = {
		.instance = instance,
		.baudrate = 115200,
		.data_bits = bits,
		.rx_buf_size = 16,
	};
#ifdef OVE_HEAP_UART
	return ove_uart_create(uart, &cfg);
#else
	static ove_uart_storage_t storage;
	static uint8_t rx[16];
	return ove_uart_init(uart, &storage, rx, &cfg);
#endif
}

static void reject(unsigned instance, unsigned bits, int error, const char *name)
{
	ove_uart_t uart = NULL;
	check(open_port(&uart, instance, bits) == error && !uart, name);
	if (uart)
		close_port(uart);
}

int main(void)
{
	ove_uart_t uart = NULL;
	reject(2, 8, OVE_ERR_BUSY, "chosen console reserved");
	reject(OVE_UART_DATA, 9, OVE_ERR_NOT_SUPPORTED, "byte FIFO rejects nine bits");
	check(!configured, "reserved and unsupported opens skip configure");
	refuse = 1;
	reject(OVE_UART_DATA, 8, OVE_ERR_NOT_SUPPORTED, "configure failure");
	refuse = 0;
	reject(0, 8, OVE_ERR_NOT_SUPPORTED, "missing IRQ callback setter");
	reject(0, 8, OVE_ERR_NOT_SUPPORTED, "callback failure releases claim");
	check(!enables, "no RX enable on rejection");
	check(!disables, "no RX disable on rejection");
	check(open_port(&uart, OVE_UART_DATA, 8) == OVE_OK && enabled && callback &&
		      context == uart,
	      "retry and install callback");
	if (!uart || !callback)
		exit(1);
	int before = configured;
	reject(OVE_UART_DATA, 8, OVE_ERR_BUSY, "duplicate owner");
	check(configured == before, "duplicate skips configure");
	ready = -ENOTSUP;
	callback(DEVICE_DT_GET(DT_NODELABEL(usart2)), context);
	check(updates == 1 && !reads, "negative readiness stops IRQ");
	updates = reads = 0;
	ready = 1;
	callback(DEVICE_DT_GET(DT_NODELABEL(usart2)), context);
	check(updates == 1 && reads == 1, "empty FIFO stops IRQ");
	updates = reads = 0;
	remaining = 2;
	size_t count = 0;
	uint8_t bytes[2];
	check(ove_uart_write(uart, "X", 1, 0, &count) == OVE_OK && count == 1 && sent == 'X',
	      "TX while receiving");
	check(ove_uart_read(uart, bytes, 2, 0, &count) == OVE_OK && count == 2 && bytes[0] == 2 &&
		      bytes[1] == 1 && updates == 1 && reads == 3,
	      "drain RX through short read");
	close_port(uart);
	check(!callback && !context && !enabled, "close disables RX and detaches callback pair");
	uart = NULL;
	check(open_port(&uart, OVE_UART_DATA, 8) == OVE_OK, "reopen");
	close_port(uart);
	printf("Zephyr UART native boundary: failures=%d\n", failures);
	exit(failures != 0);
}
