/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "f746_i2c3.h"
#include "stm32746g_discovery.h"

#define CODEC_ADDR (AUDIO_I2C_ADDRESS >> 1)
#define CODEC_TIMEOUT_NS 1000000000ULL

/* Audio graph ownership serializes setup. Cube callbacks have no context
 * argument or write status, so latch the first transfer error here. */
static ove_i2c_t bus;
static int status;

static void codec_noop(void)
{
}

static void codec_write(uint8_t addr, uint16_t reg, uint16_t value)
{
	const uint8_t bytes[] = {reg >> 8, (uint8_t)reg, value >> 8, (uint8_t)value};
	if (status == OVE_OK)
		status = ove_i2c_write(bus, addr, bytes, sizeof(bytes), CODEC_TIMEOUT_NS);
}

static uint16_t read_register(uint8_t addr, uint16_t reg)
{
	const uint8_t tx[] = {reg >> 8, (uint8_t)reg};
	uint8_t rx[2];
	if (status == OVE_OK)
		status = ove_i2c_write_read(bus, addr, tx, sizeof(tx), rx, sizeof(rx),
					    CODEC_TIMEOUT_NS);
	return status == OVE_OK ? (rx[0] << 8) | rx[1] : 0;
}

/* Cube declares an eight-bit read callback. Probe the full ID directly. */
static inline uint8_t codec_read(uint8_t addr, uint16_t reg)
{
	return (uint8_t)read_register(addr, reg);
}

#define AUDIO_IO_Init codec_noop
#define AUDIO_IO_DeInit codec_noop
#define AUDIO_IO_Read codec_read
#define AUDIO_IO_Write codec_write
#define AUDIO_IO_Delay HAL_Delay
#include "wm8994.c"

static void configure(uint32_t sample_rate, int input_device)
{
	if (read_register(CODEC_ADDR, WM8994_CHIPID_ADDR) != WM8994_ID) {
		if (status == OVE_OK)
			status = OVE_ERR_NOT_FOUND;
		return;
	}

	uint16_t input = input_device ? INPUT_DEVICE_DIGITAL_MICROPHONE_2
				      : INPUT_DEVICE_INPUT_LINE_1;
	if (wm8994_Reset(CODEC_ADDR) != 0 || status != OVE_OK ||
	    wm8994_Init(CODEC_ADDR, input | OUTPUT_DEVICE_HEADPHONE, 70, sample_rate) != 0 ||
	    status != OVE_OK) {
		if (status == OVE_OK)
			status = OVE_ERR_IO;
		return;
	}

	/* Override BSP defaults — must match reference order exactly */

	/* Power Management 1: disable speaker output amps */
	codec_write(CODEC_ADDR, 0x01, 0x0313);

	/* Power Management 3: disable speaker mixer amps */
	codec_write(CODEC_ADDR, 0x03, 0x0030);

	/* Input mixer: remove output-to-input feedback and +30dB boost */
	codec_write(CODEC_ADDR, 0x29, 0x0020);
	codec_write(CODEC_ADDR, 0x2A, 0x0020);

	/* Speaker Mixer: disconnect DAC2 */
	codec_write(CODEC_ADDR, 0x36, 0x0000);

	/* Output Mixer 1 & 2: route DAC1 to headphone output */
	codec_write(CODEC_ADDR, 0x2D, 0x0100);
	codec_write(CODEC_ADDR, 0x2E, 0x0100);

	/* HP volume: +1dB */
	codec_write(CODEC_ADDR, 0x1C, 0x01FA);
	codec_write(CODEC_ADDR, 0x1D, 0x01FA);

	/* ADC digital volume: 0dB */
	codec_write(CODEC_ADDR, 0x400, 0x01C0);
	codec_write(CODEC_ADDR, 0x401, 0x01C0);

	if (input_device) {
		/* DMIC mode overrides */
		codec_write(CODEC_ADDR, 0x420, 0x0000);
		codec_write(CODEC_ADDR, 0x404, 0x01D8);
		codec_write(CODEC_ADDR, 0x405, 0x01D8);
	}

	/* Enable oversampling for better SNR */
	codec_write(CODEC_ADDR, 0x620, 0x0002);
}

int ove_board_audio_codec_init(uint32_t sample_rate, int input_device)
{
	int ret = f746_i2c3_acquire(&bus);
	if (ret != OVE_OK)
		return ret;
	/* Cube advances ColdStartup even when its write callback fails. */
	uint8_t cold = ColdStartup;
	status = OVE_OK;
	configure(sample_rate, input_device);
	if (status != OVE_OK)
		ColdStartup = cold;
	f746_i2c3_release();
	bus = NULL;
	return status;
}
