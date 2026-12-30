/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <cmocka.h>
#include "f746_i2c3.h"
#include "stm32746g_discovery.h"
#include "ove/ft5336.h"
#include "ove/hal/hal_i2c.h"

int ove_board_audio_codec_init(uint32_t sample_rate, int input_device);

static uint16_t codec_id = 0x8994;
static unsigned codec_writes, fail_at, startup, startup_delay, last_reg;
static int probe_error, poll_touch, dmic;

void HAL_Delay(uint32_t ms)
{
	if (last_reg == 0x110)
		startup_delay = ms;
	if (poll_touch)
		assert_int_equal(ove_ft5336_read(NULL, NULL, NULL), OVE_OK);
}

static unsigned opens, closes, probes, writes;
static ove_i2c_t active;
static uint8_t chip_id = 0x51;
static int open_result, mode_result;

int ove_hal_i2c_open(ove_i2c_t bus, const struct ove_i2c_cfg *cfg)
{
	assert_null(active);
	assert_int_equal(cfg->instance, 2);
	assert_int_equal(cfg->speed, OVE_I2C_SPEED_FAST);
	if (open_result)
		return open_result;
	++opens;
	active = bus;
	return OVE_OK;
}

void ove_hal_i2c_close(ove_i2c_t bus)
{
	assert_ptr_equal(bus, active);
	++closes;
	active = NULL;
}

int ove_hal_i2c_validate_transfer(ove_i2c_t bus, size_t tx, size_t rx, int async)
{
	(void)tx;
	(void)rx;
	assert_ptr_equal(bus, active);
	assert_false(async);
	return OVE_OK;
}

int ove_hal_i2c_read(ove_i2c_t bus, uint16_t address, void *data, size_t len, uint64_t timeout)
{
	(void)bus;
	(void)address;
	(void)data;
	(void)len;
	(void)timeout;
	return OVE_ERR_NOT_SUPPORTED;
}

int ove_hal_i2c_write(ove_i2c_t bus, uint16_t address, const void *data, size_t len,
		      uint64_t timeout)
{
	(void)bus;
	(void)timeout;
	if (address == 0x1a) {
		const uint8_t *b = data;
		assert_int_equal(len, 4);
		last_reg = (b[0] << 8) | b[1];
		unsigned value = (b[2] << 8) | b[3];
		if (!codec_writes)
			assert_memory_equal(data, "\0\0\0\0", 4);
		if (last_reg == 0x110)
			startup = value;
		if (last_reg == 0x405 && value == 0x01d8)
			dmic = 1;
		++codec_writes;
		if (codec_writes == fail_at || (dmic && last_reg == 0x620 && fail_at == 0))
			return OVE_ERR_BUS_NACK;
		return OVE_OK;
	}
	assert_int_equal(address, 0x38);
	assert_int_equal(len, 2);
	assert_memory_equal(data, "\xa4\x00", 2);
	++writes;
	return mode_result;
}

int ove_hal_i2c_write_read(ove_i2c_t bus, uint16_t address, const void *write, size_t write_len,
			   void *read, size_t read_len, uint64_t timeout)
{
	(void)bus;
	(void)timeout;
	if (address == 0x1a) {
		assert_int_equal(write_len, 2);
		assert_memory_equal(write, "\0\0", 2);
		assert_int_equal(read_len, 2);
		((uint8_t *)read)[0] = codec_id >> 8;
		((uint8_t *)read)[1] = (uint8_t)codec_id;
		return probe_error;
	}
	assert_int_equal(address, 0x38);
	assert_int_equal(write_len, 1);
	assert_int_equal(read_len, 1);
	if (*(const uint8_t *)write == 0xa8) {
		++probes;
		*(uint8_t *)read = chip_id;
	} else {
		assert_int_equal(*(const uint8_t *)write, 0x02);
		*(uint8_t *)read = 0;
	}
	return OVE_OK;
}

static int external_open(ove_i2c_t *bus)
{
	static ove_i2c_storage_t storage;
	const struct ove_i2c_cfg cfg = {.instance = 2, .speed = OVE_I2C_SPEED_FAST};
	return ove_i2c_init(bus, &storage, &cfg);
}

static void admission(void **state)
{
	(void)state;
	ove_i2c_t other;
	assert_int_equal(external_open(&other), OVE_OK);
	int rc = ove_ft5336_init();
	ove_i2c_deinit(other);
	assert_int_equal(rc, OVE_ERR_BUSY);
	assert_int_equal(probes, 0);

	open_result = OVE_ERR_BUS_ERROR;
	rc = ove_ft5336_init();
	open_result = OVE_OK;
	assert_int_equal(rc, OVE_ERR_BUS_ERROR);
	assert_int_equal(ove_ft5336_init(), OVE_OK);
	assert_int_equal(external_open(&other), OVE_ERR_BUSY);
	ove_ft5336_deinit();
	assert_null(active);
}

static void probe_failure(void **state)
{
	(void)state;
	chip_id = 0;
	assert_int_equal(ove_ft5336_init(), OVE_ERR_NOT_FOUND);
	chip_id = 0x51;
	assert_null(active);

	ove_i2c_t bus;
	assert_int_equal(f746_i2c3_acquire(&bus), OVE_OK);
	mode_result = OVE_ERR_BUS_NACK;
	int rc = ove_ft5336_init();
	mode_result = OVE_OK;
	assert_ptr_equal(bus, active);
	f746_i2c3_release();
	assert_int_equal(rc, OVE_ERR_BUS_ERROR);
	assert_null(active);
	assert_int_equal(ove_ft5336_init(), OVE_OK);
	ove_ft5336_deinit();
	assert_null(active);
}

static void touch_joins(void **state)
{
	(void)state;
	ove_i2c_t bus, other;
	unsigned before = opens, ids = probes, modes = writes;
	assert_int_equal(f746_i2c3_acquire(&bus), OVE_OK);
	int rc = ove_ft5336_init();
	if (rc != OVE_OK)
		f746_i2c3_release();
	assert_int_equal(rc, OVE_OK);
	assert_int_equal(ove_ft5336_init(), OVE_OK);
	assert_int_equal(probes, ids + 1);
	assert_int_equal(writes, modes + 1);
	ove_ft5336_deinit();
	ove_ft5336_deinit();
	assert_ptr_equal(bus, active);
	assert_int_equal(external_open(&other), OVE_ERR_BUSY);
	f746_i2c3_release();
	assert_int_equal(opens, before + 1);
	assert_int_equal(closes, opens);
	assert_int_equal(external_open(&other), OVE_OK);
	ove_i2c_deinit(other);
}

static pthread_barrier_t overlap;
static ove_i2c_t borrowed;
static int result;

static void *borrow(void *unused)
{
	(void)unused;
	result = f746_i2c3_acquire(&borrowed);
	pthread_barrier_wait(&overlap);
	pthread_barrier_wait(&overlap);
	if (result == OVE_OK)
		f746_i2c3_release();
	return NULL;
}

static void touch_stays(void **state)
{
	(void)state;
	pthread_t thread;
	unsigned before = opens;
	assert_int_equal(ove_ft5336_init(), OVE_OK);
	assert_int_equal(pthread_barrier_init(&overlap, NULL, 2), 0);
	assert_int_equal(pthread_create(&thread, NULL, borrow, NULL), 0);
	pthread_barrier_wait(&overlap);
	int during = ove_ft5336_read(NULL, NULL, NULL);
	pthread_barrier_wait(&overlap);
	assert_int_equal(pthread_join(thread, NULL), 0);
	pthread_barrier_destroy(&overlap);
	assert_int_equal(during, OVE_OK);
	assert_int_equal(ove_ft5336_read(NULL, NULL, NULL), OVE_OK);
	assert_int_equal(result, OVE_OK);
	assert_ptr_equal(borrowed, active);
	ove_ft5336_deinit();
	assert_int_equal(opens, before + 1);
	assert_int_equal(closes, opens);
}

static int setup(int mic, unsigned nack)
{
	codec_writes = startup = startup_delay = last_reg = dmic = 0;
	fail_at = nack;
	return ove_board_audio_codec_init(44100, mic);
}

static void codec(void **state)
{
	(void)state;
	ove_i2c_t other;
	assert_int_equal(external_open(&other), OVE_OK);
	assert_int_equal(setup(1, 0), OVE_ERR_BUSY);
	ove_i2c_deinit(other);

	probe_error = OVE_ERR_BUS_NACK;
	assert_int_equal(setup(1, 0), OVE_ERR_BUS_NACK);
	assert_null(active);
	probe_error = OVE_OK;
	codec_id = 0x0094;
	assert_int_equal(setup(1, 0), OVE_ERR_NOT_FOUND);
	assert_int_equal(codec_writes, 0);
	assert_null(active);
	codec_id = 0x8994;
	for (unsigned i = 1; i <= 2; ++i) {
		assert_int_equal(setup(1, i), OVE_ERR_BUS_NACK);
		assert_int_equal(codec_writes, i);
		assert_null(active);
	}

	/* Fail the final write after the microphone overrides. */
	assert_int_equal(setup(1, 0), OVE_ERR_BUS_NACK);
	assert_int_equal(startup, 0x8100);
	assert_int_equal(last_reg, 0x620);
	assert_null(active);

	assert_int_equal(ove_ft5336_init(), OVE_OK);
	unsigned before = opens;
	poll_touch = 1;
	assert_int_equal(setup(1, UINT32_MAX), OVE_OK);
	poll_touch = 0;
	assert_int_equal(startup, 0x8100);
	assert_int_equal(startup_delay, 300);
	assert_true(dmic);
	assert_int_equal(opens, before);
	assert_int_equal(ove_ft5336_read(NULL, NULL, NULL), OVE_OK);
	ove_ft5336_deinit();
	assert_null(active);

	assert_int_equal(setup(0, UINT32_MAX), OVE_OK);
	assert_int_equal(startup, 0x8108);
	assert_int_equal(startup_delay, 50);
	assert_false(dmic);
	assert_int_equal(last_reg, 0x620);
	assert_null(active);
	assert_int_equal(opens, closes);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(admission),   cmocka_unit_test(probe_failure),
		cmocka_unit_test(touch_joins), cmocka_unit_test(touch_stays),
		cmocka_unit_test(codec),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
