/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove_config.h"

#ifdef CONFIG_OVE_I2S

#include "ove/i2s.h"
#include "ove/hal/hal_i2s.h"
#include "ove_backend_common.h"

#include <string.h>

/* ── Lifecycle ───────────────────────────────────────────────────── */

/* The supported board shares one DMA callback target across all instances.
 * &owner reserves the bus during setup and teardown. Only a live handle
 * can transition back to teardown. */
static void *owner;

static int i2s_reserve(void *expected)
{
	return __atomic_compare_exchange_n(&owner, &expected, &owner, 0, __ATOMIC_ACQUIRE,
					   __ATOMIC_RELAXED);
}

static int i2s_open(ove_i2s_t *i2s, ove_i2s_storage_t *storage, void *tx_dma_buf, void *rx_dma_buf,
		    const struct ove_i2s_cfg *cfg)
{
	if (i2s == NULL || cfg == NULL || cfg->sample_rate == 0)
		return OVE_ERR_INVALID_PARAM;
	size_t bytes = ove_i2s_dma_bytes_(cfg);
	if (bytes == 0)
		return OVE_ERR_INVALID_PARAM;
	int ret = ove_hal_i2s_validate(cfg, storage, tx_dma_buf, rx_dma_buf);
	if (ret != OVE_OK)
		return ret;
	if (!i2s_reserve(NULL))
		return OVE_ERR_BUSY;

#ifdef OVE_HEAP_I2S
	int allocated = storage == NULL;
	if (allocated) {
		ret = OVE_ERR_NO_MEMORY;
		storage = OVE_BACKEND_MALLOC(sizeof(*storage));
		if (storage == NULL)
			goto cleanup;
		if (cfg->direction & OVE_I2S_DIR_TX) {
			tx_dma_buf = OVE_BACKEND_MALLOC(bytes);
			if (tx_dma_buf == NULL)
				goto cleanup;
		}
		if (cfg->direction & OVE_I2S_DIR_RX) {
			rx_dma_buf = OVE_BACKEND_MALLOC(bytes);
			if (rx_dma_buf == NULL)
				goto cleanup;
		}
	}
#endif

	memset(storage, 0, sizeof(*storage));

	storage->instance = cfg->instance;
	storage->sample_rate = cfg->sample_rate;
	storage->bit_depth = cfg->bit_depth;
	storage->channels = cfg->channels;
	storage->direction = (uint8_t)cfg->direction;
	storage->dma_buf_samples = cfg->dma_buf_samples;
	storage->tx_dma_buf = (cfg->direction & OVE_I2S_DIR_TX) ? tx_dma_buf : NULL;
	storage->rx_dma_buf = (cfg->direction & OVE_I2S_DIR_RX) ? rx_dma_buf : NULL;
	storage->half_buf_bytes = (cfg->dma_buf_samples / 2) * (cfg->bit_depth / 8);

	ret = ove_hal_i2s_open(storage, cfg);
	if (ret == OVE_OK) {
		__atomic_store_n(&owner, storage, __ATOMIC_RELEASE);
		*i2s = storage;
		return OVE_OK;
	}
#ifdef OVE_HEAP_I2S
cleanup:
	if (allocated) {
		OVE_BACKEND_FREE(rx_dma_buf);
		OVE_BACKEND_FREE(tx_dma_buf);
		OVE_BACKEND_FREE(storage);
	}
#endif
	__atomic_store_n(&owner, NULL, __ATOMIC_RELEASE);
	return ret;
}

int ove_i2s_init(ove_i2s_t *i2s, ove_i2s_storage_t *storage, void *tx_dma_buf, void *rx_dma_buf,
		 const struct ove_i2s_cfg *cfg)
{
	if (storage == NULL || cfg == NULL)
		return OVE_ERR_INVALID_PARAM;
	if ((cfg->direction & OVE_I2S_DIR_TX) && tx_dma_buf == NULL)
		return OVE_ERR_INVALID_PARAM;
	if ((cfg->direction & OVE_I2S_DIR_RX) && rx_dma_buf == NULL)
		return OVE_ERR_INVALID_PARAM;
	return i2s_open(i2s, storage, tx_dma_buf, rx_dma_buf, cfg);
}

void ove_i2s_deinit(ove_i2s_t i2s)
{
	if (i2s == NULL || !i2s_reserve(i2s))
		return;
	ove_hal_i2s_close(i2s);
	__atomic_store_n(&owner, NULL, __ATOMIC_RELEASE);
}

#ifdef OVE_HEAP_I2S
int ove_i2s_create(ove_i2s_t *i2s, const struct ove_i2s_cfg *cfg)
{
	return i2s_open(i2s, NULL, NULL, NULL, cfg);
}

void ove_i2s_destroy(ove_i2s_t i2s)
{
	if (i2s == NULL || !i2s_reserve(i2s))
		return;
	void *tx = i2s->tx_dma_buf;
	void *rx = i2s->rx_dma_buf;
	ove_hal_i2s_close(i2s);
	OVE_BACKEND_FREE(rx);
	OVE_BACKEND_FREE(tx);
	OVE_BACKEND_FREE(i2s);
	__atomic_store_n(&owner, NULL, __ATOMIC_RELEASE);
}
#endif /* OVE_HEAP_I2S */

/* ── Callbacks ───────────────────────────────────────────────────── */

int ove_i2s_set_rx_callback(ove_i2s_t i2s, ove_i2s_cb_t cb, void *user_data)
{
	if (i2s == NULL)
		return OVE_ERR_INVALID_PARAM;
	i2s->rx_cb = cb;
	i2s->rx_cb_user_data = user_data;
	return OVE_OK;
}

int ove_i2s_set_tx_callback(ove_i2s_t i2s, ove_i2s_cb_t cb, void *user_data)
{
	if (i2s == NULL)
		return OVE_ERR_INVALID_PARAM;
	i2s->tx_cb = cb;
	i2s->tx_cb_user_data = user_data;
	return OVE_OK;
}

/* ── Stream control ──────────────────────────────────────────────── */

int ove_i2s_start(ove_i2s_t i2s)
{
	if (i2s == NULL)
		return OVE_ERR_INVALID_PARAM;
	return ove_hal_i2s_start(i2s);
}

int ove_i2s_stop(ove_i2s_t i2s)
{
	if (i2s == NULL)
		return OVE_ERR_INVALID_PARAM;
	return ove_hal_i2s_stop(i2s);
}

int ove_i2s_pause(ove_i2s_t i2s)
{
	if (i2s == NULL)
		return OVE_ERR_INVALID_PARAM;
	return ove_hal_i2s_pause(i2s);
}

int ove_i2s_resume(ove_i2s_t i2s)
{
	if (i2s == NULL)
		return OVE_ERR_INVALID_PARAM;
	return ove_hal_i2s_resume(i2s);
}

/* ── Buffer access ───────────────────────────────────────────────── */

void *ove_i2s_rx_buf(ove_i2s_t i2s)
{
	if (i2s == NULL || i2s->rx_dma_buf == NULL)
		return NULL;
	if (i2s->rx_completed_half == 0)
		return i2s->rx_dma_buf;
	return (uint8_t *)i2s->rx_dma_buf + i2s->half_buf_bytes;
}

void *ove_i2s_tx_buf(ove_i2s_t i2s)
{
	if (i2s == NULL || i2s->tx_dma_buf == NULL)
		return NULL;
	if (i2s->tx_completed_half == 0)
		return i2s->tx_dma_buf;
	return (uint8_t *)i2s->tx_dma_buf + i2s->half_buf_bytes;
}

size_t ove_i2s_half_buf_size(ove_i2s_t i2s)
{
	if (i2s == NULL)
		return 0;
	return i2s->half_buf_bytes;
}

/* ── ISR helpers (called by backend DMA callbacks) ───────────────── */

void ove_i2s_rx_half_cplt_isr(ove_i2s_t i2s)
{
	i2s->rx_completed_half = 0;
	if (i2s->rx_cb)
		i2s->rx_cb(i2s, i2s->rx_cb_user_data);
}

void ove_i2s_rx_cplt_isr(ove_i2s_t i2s)
{
	i2s->rx_completed_half = 1;
	if (i2s->rx_cb)
		i2s->rx_cb(i2s, i2s->rx_cb_user_data);
}

void ove_i2s_tx_half_cplt_isr(ove_i2s_t i2s)
{
	i2s->tx_completed_half = 0;
	if (i2s->tx_cb)
		i2s->tx_cb(i2s, i2s->tx_cb_user_data);
}

void ove_i2s_tx_cplt_isr(ove_i2s_t i2s)
{
	i2s->tx_completed_half = 1;
	if (i2s->tx_cb)
		i2s->tx_cb(i2s, i2s->tx_cb_user_data);
}

#endif /* CONFIG_OVE_I2S */
