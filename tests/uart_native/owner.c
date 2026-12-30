/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ove/hal/hal_uart.h"
#include "ove/storage.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>

static int failed, opens, closes, writes, flushes;
static int open_result, rx_result;
static struct ove_uart_cfg cfg = {
	.instance = 1, .baudrate = 115200, .data_bits = 8, .rx_buf_size = 8};
static struct ove_uart_cfg static_cfg = {
	.instance = 2, .baudrate = 115200, .data_bits = 8, .rx_buf_size = 16};
static int evaluations;
OVE_UART_DEFINE_STATIC(static_uart, 8, (evaluations++, &static_cfg));

#define CHECK(expr)                                                   \
	do {                                                          \
		if (!(expr)) {                                        \
			fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
			failed = 1;                                   \
		}                                                     \
	} while (0)
#define REQUIRE(expr)                                                 \
	do {                                                          \
		if (!(expr)) {                                        \
			fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
			return 1;                                     \
		}                                                     \
	} while (0)

int ove_hal_uart_open(ove_uart_t uart, const struct ove_uart_cfg *config)
{
	opens++;
	return open_result;
}

int ove_hal_uart_rx_enable(ove_uart_t uart)
{
	return rx_result;
}

static void check_busy(ove_uart_t owner)
{
	ove_uart_storage_t storage = {0};
	uint8_t buf[8];
	ove_uart_t out = owner;
	int before = opens;
	int rc = ove_uart_init(&out, &storage, buf, &cfg);
	CHECK(rc == OVE_ERR_BUSY);
	CHECK(out == owner && storage.baudrate == 0 && opens == before);
	if (rc == OVE_OK)
		ove_uart_deinit(out);
}

void ove_hal_uart_close(ove_uart_t uart)
{
	static int nested;
	closes++;
	if (!nested && uart->instance == cfg.instance) {
		nested = 1;
		check_busy(uart);
		nested = 0;
	}
}

static void check_tx_lock(ove_uart_t uart)
{
	int rc = pthread_mutex_trylock(&uart->tx_mtx->mtx);
	CHECK(rc == EBUSY);
	if (rc == 0)
		pthread_mutex_unlock(&uart->tx_mtx->mtx);
}

int ove_hal_uart_tx(ove_uart_t uart, const void *data, size_t len, uint64_t timeout_ns,
		    size_t *written)
{
	char byte = 0;
	size_t count = 0;
	writes++;
	check_tx_lock(uart);
	ove_uart_rx_isr_push(uart, "R", 1);
	CHECK(ove_uart_read(uart, &byte, 1, 0, &count) == OVE_OK);
	CHECK(count == 1 && byte == 'R');
	if (written)
		*written = len;
	return OVE_OK;
}

int ove_hal_uart_tx_flush(ove_uart_t uart)
{
	flushes++;
	check_tx_lock(uart);
	return OVE_OK;
}

int main(void)
{
	REQUIRE(static_uart != NULL);
	CHECK(static_uart->rx_buf_size == 8);
	CHECK(static_cfg.rx_buf_size == 16 && evaluations == 1);

	struct ove_uart_cfg other = cfg;
	other.instance = 999;
	ove_uart_storage_t first = {0}, second = {0};
	uint8_t buf[8], other_buf[8];
	ove_uart_t owner = NULL, peer = NULL;
	REQUIRE(ove_uart_init(&peer, &second, other_buf, &other) == OVE_OK);
	owner = peer;
	open_result = OVE_ERR_IO;
	CHECK(ove_uart_init(&owner, &first, buf, &cfg) == OVE_ERR_IO);
	CHECK(owner == peer && closes == 0);
	open_result = OVE_OK;
	owner = peer;
	rx_result = OVE_ERR_IO;
	CHECK(ove_uart_init(&owner, &first, buf, &cfg) == OVE_ERR_IO);
	CHECK(owner == peer && closes == 1);
	rx_result = OVE_OK;
	REQUIRE(ove_uart_init(&owner, &first, buf, &cfg) == OVE_OK);
	check_busy(owner);
#ifdef OVE_HEAP_UART
	ove_uart_t heap = peer;
	int rc = ove_uart_create(&heap, &cfg);
	CHECK(rc == OVE_ERR_BUSY && heap == peer);
	if (rc == OVE_OK)
		ove_uart_destroy(heap);
#endif
	CHECK(ove_uart_write(owner, "T", 1, 0, NULL) == OVE_OK);
	CHECK(ove_uart_flush(owner) == OVE_OK);
	CHECK(writes == 1 && flushes == 1);
	ove_uart_deinit(owner);
#ifdef OVE_HEAP_UART
	open_result = OVE_ERR_IO;
	heap = peer;
	CHECK(ove_uart_create(&heap, &cfg) == OVE_ERR_IO);
	CHECK(heap == peer);
	open_result = OVE_OK;
	rx_result = OVE_ERR_IO;
	heap = peer;
	CHECK(ove_uart_create(&heap, &cfg) == OVE_ERR_IO);
	CHECK(heap == peer);
	rx_result = OVE_OK;
	REQUIRE(ove_uart_create(&heap, &cfg) == OVE_OK);
	check_busy(heap);
	ove_uart_destroy(heap);
#endif
	REQUIRE(ove_uart_init(&owner, &first, buf, &cfg) == OVE_OK);
	ove_uart_deinit(owner);
	ove_uart_deinit(peer);
	ove_uart_deinit(static_uart);
	return failed;
}
