/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
/* Like Cube, advance startup even if the void callback lost a write. */
#define WM8994_CHIPID_ADDR 0
#define WM8994_ID 0x8994
#define OUTPUT_DEVICE_HEADPHONE 2
#define INPUT_DEVICE_DIGITAL_MICROPHONE_2 0x200
#define INPUT_DEVICE_INPUT_LINE_1 0x300
static uint8_t ColdStartup = 1;

static uint32_t wm8994_Reset(uint16_t addr)
{
	AUDIO_IO_Write(addr, 0, 0);
	return 0;
}

static uint32_t wm8994_Init(uint16_t addr, uint16_t devices, uint8_t volume, uint32_t rate)
{
	AUDIO_IO_Init();
	(void)AUDIO_IO_Read;
	if ((devices != 0x202 && devices != 0x302) || volume != 70 || rate != 44100)
		return 1;
	uint32_t delay = ColdStartup ? 300 : 50;
	AUDIO_IO_Write(addr, 0x110, ColdStartup ? 0x8100 : 0x8108);
	ColdStartup = 0;
	AUDIO_IO_Delay(delay);
	AUDIO_IO_Write(addr, 0x420, 0);
	return 0;
}
