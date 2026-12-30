/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove_config.h"

#ifdef CONFIG_OVE_UART

#include "ove/uart.h"
#include "ove/hal/hal_uart.h"
#include "ove/sync.h"
#include "ove/stream.h"
#include "ove_backend_common.h"
#include "ove_bus_claim.h"

#include <string.h>

/* ── Lifecycle ───────────────────────────────────────────────────── */

static struct ove_bus_claims uart_claims;

/* A null storage pointer requests heap allocation after claiming the port. */
static int uart_open(ove_uart_t *uart, ove_uart_storage_t *storage, void *rx_buf,
		     const struct ove_uart_cfg *cfg)
{
	if (uart == NULL || cfg == NULL || cfg->rx_buf_size == 0 || cfg->baudrate == 0)
		return OVE_ERR_INVALID_PARAM;

	unsigned int instance = cfg->instance;
	int ret = ove_bus_claim(&uart_claims, instance);
	if (ret != OVE_OK)
		return ret;

#ifdef OVE_HEAP_UART
	int allocated = storage == NULL;
	if (allocated) {
		ret = OVE_ERR_NO_MEMORY;
		storage = OVE_BACKEND_MALLOC(sizeof(*storage));
		if (storage == NULL)
			goto fail;
		rx_buf = OVE_BACKEND_MALLOC(cfg->rx_buf_size);
		if (rx_buf == NULL)
			goto fail;
		memset(storage, 0, sizeof(*storage));
	}
#endif
	storage->instance = instance;
	storage->baudrate = cfg->baudrate;
	storage->rx_buf = rx_buf;
	storage->rx_buf_size = cfg->rx_buf_size;

	/* Initialise the RX stream (trigger = 1 byte) */
	ret = ove_stream_init(&storage->rx_stream, &storage->rx_stream_storage, rx_buf,
			      cfg->rx_buf_size, 1);
	if (ret != OVE_OK)
		goto fail;

	/* Initialise the TX mutex */
	ret = ove_mutex_init(&storage->tx_mtx, &storage->tx_mtx_storage);
	if (ret != OVE_OK)
		goto deinit_stream;

	/* Open the hardware peripheral and enable RX */
	ret = ove_hal_uart_open(storage, cfg);
	if (ret != OVE_OK)
		goto deinit_mutex;

	ret = ove_hal_uart_rx_enable(storage);
	if (ret != OVE_OK) {
		ove_hal_uart_close(storage);
		goto deinit_mutex;
	}

	*uart = storage;
	return OVE_OK;

deinit_mutex:
	ove_mutex_deinit(storage->tx_mtx);
deinit_stream:
	ove_stream_deinit(storage->rx_stream);
fail:
#ifdef OVE_HEAP_UART
	if (allocated) {
		if (rx_buf != NULL)
			OVE_BACKEND_FREE(rx_buf);
		if (storage != NULL)
			OVE_BACKEND_FREE(storage);
	}
#endif
	ove_bus_release(&uart_claims, instance);
	return ret;
}

int ove_uart_init(ove_uart_t *uart, ove_uart_storage_t *storage, void *rx_buf,
		  const struct ove_uart_cfg *cfg)
{
	if (storage == NULL || rx_buf == NULL)
		return OVE_ERR_INVALID_PARAM;
	return uart_open(uart, storage, rx_buf, cfg);
}

static void uart_close(ove_uart_t uart, int destroy)
{
	if (uart == NULL)
		return;
	unsigned int instance = uart->instance;
	ove_hal_uart_close(uart);
	ove_mutex_deinit(uart->tx_mtx);
	ove_stream_deinit(uart->rx_stream);
#ifdef OVE_HEAP_UART
	if (destroy) {
		OVE_BACKEND_FREE(uart->rx_buf);
		OVE_BACKEND_FREE(uart);
	}
#else
	(void)destroy;
#endif
	ove_bus_release(&uart_claims, instance);
}

void ove_uart_deinit(ove_uart_t uart)
{
	uart_close(uart, 0);
}

#ifdef OVE_HEAP_UART
int ove_uart_create(ove_uart_t *uart, const struct ove_uart_cfg *cfg)
{
	return uart_open(uart, NULL, NULL, cfg);
}

void ove_uart_destroy(ove_uart_t uart)
{
	uart_close(uart, 1);
}
#endif /* OVE_HEAP_UART */

/* ── Operations ──────────────────────────────────────────────────── */

int ove_uart_write(ove_uart_t uart, const void *data, size_t len, uint64_t timeout_ns,
		   size_t *bytes_written)
{
	int ret;

	if (uart == NULL || (data == NULL && len > 0))
		return OVE_ERR_INVALID_PARAM;

	ret = ove_mutex_lock(uart->tx_mtx, OVE_WAIT_FOREVER);
	if (ret != OVE_OK)
		return ret;
	ret = ove_hal_uart_tx(uart, data, len, timeout_ns, bytes_written);
	ove_mutex_unlock(uart->tx_mtx);

	return ret;
}

int ove_uart_read(ove_uart_t uart, void *buf, size_t len, uint64_t timeout_ns, size_t *bytes_read)
{
	if (uart == NULL || buf == NULL || len == 0)
		return OVE_ERR_INVALID_PARAM;

	return ove_stream_receive(uart->rx_stream, buf, len, timeout_ns, bytes_read);
}

size_t ove_uart_bytes_available(ove_uart_t uart)
{
	if (uart == NULL)
		return 0;
	return ove_stream_bytes_available(uart->rx_stream);
}

int ove_uart_flush(ove_uart_t uart)
{
	if (uart == NULL)
		return OVE_ERR_INVALID_PARAM;
	int ret = ove_mutex_lock(uart->tx_mtx, OVE_WAIT_FOREVER);
	if (ret != OVE_OK)
		return ret;
	ret = ove_hal_uart_tx_flush(uart);
	ove_mutex_unlock(uart->tx_mtx);
	return ret;
}

/* ── ISR helper ──────────────────────────────────────────────────── */

void ove_uart_rx_isr_push(ove_uart_t uart, const void *data, size_t len)
{
	if (uart == NULL || data == NULL || len == 0)
		return;
	/* A full RX stream drops the excess; the stream reports that only through
	 * bytes_sent, never as an error, so there is nothing to act on here. */
	int rc = ove_stream_send_from_isr(uart->rx_stream, data, len, NULL);
	(void)rc;
}

int ove_uart_set_rx_notify(ove_uart_t uart, ove_notify_cb cb, void *user_data)
{
	if (uart == NULL)
		return OVE_ERR_INVALID_PARAM;
	return ove_stream_set_notify(uart->rx_stream, cb, user_data);
}

#endif /* CONFIG_OVE_UART */
