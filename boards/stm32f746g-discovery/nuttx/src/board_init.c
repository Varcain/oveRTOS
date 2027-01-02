/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 *
 * STM32F746G-Discovery NuttX board bring-up for I2C3 and the Linux
 * personality's QSPI-XIP rootfs, plus the raw LTDC framebuffer HAL.
 * NuttX board startup configures SDRAM timing and initializes LTDC.
 */

#include <nuttx/config.h>
#include "ove_config.h"
#include <stdint.h>
#if defined(CONFIG_OVE_I2C)
#if !defined(CONFIG_STM32F7_I2C3) || !defined(CONFIG_I2C_DRIVER)
#error "OVE_I2C requires NuttX STM32F7_I2C3 and I2C_DRIVER for /dev/i2c2"
#endif
#include <nuttx/i2c/i2c_master.h>
#endif
#include <nuttx/spi/qspi.h> /* qspi_meminfo_s / qspi_cmdinfo_s + QSPI_* ops + QSPIMEM_/QSPICMD_ */

#include "ove/hal/hal_board.h"
#include "ove/types.h"
#if defined(CONFIG_OVE_FB)
#include "ove/hal/hal_fb.h"
#include "ove/fb.h"
#include "board_desc.h" /* OVE_DISPLAY_WIDTH / OVE_DISPLAY_HEIGHT */
#endif

/* stm32f7_qspi_* are arch-private (arch/arm/src/stm32f7/stm32_qspi.h — not on the app
 * include path); this is a BUILD_FLAT link so they resolve at final link.  Forward-declare. */
struct qspi_dev_s;
extern struct qspi_dev_s *stm32f7_qspi_initialize(int intf);
extern void stm32f7_qspi_enter_memorymapped(struct qspi_dev_s *dev,
					    const struct qspi_meminfo_s *meminfo, uint32_t lpto);

#if defined(CONFIG_OVE_I2C)
/* NuttX numbers STM32 peripherals from one, while ove's portable I2C instances
 * are zero-based. Expose physical I2C3 as /dev/i2c2 for nuttx_i2c.c. */
extern struct i2c_master_s *stm32_i2cbus_initialize(int port);
extern int stm32_i2cbus_uninitialize(struct i2c_master_s *dev);

static void board_i2c3_register(void)
{
	struct i2c_master_s *i2c = stm32_i2cbus_initialize(3);
	/* A registered device keeps the bus reference for the board's lifetime. */
	if (i2c != NULL && i2c_register(i2c, 2) < 0)
		(void)stm32_i2cbus_uninitialize(i2c);
}
#endif

#if defined(CONFIG_OVE_LINUX_ROOTFS_QSPI)
/* Bring the N25Q128A up in memory-mapped QUAD-read mode at 0x90000000, matching the
 * proven FreeRTOS/Cube path exactly: 0xEB (QUAD I/O fast read, 1-4-4), 10 dummy
 * cycles, 108 MHz (the N25Q128A's rated quad ceiling; 216 MHz kernel clock / 2), matching
 * FreeRTOS/Cube.  The FDPIC guest XIPs its code + rodata from here, so this clock gates render
 * throughput (lvbench render 62 -> 38 ms across 54 -> 108 MHz, 5/5 clean on silicon).  Two config
 * fixes the stock NuttX path lacked — found by cross-referencing the Cube BSP field-by-field and by
 * diffing the LIVE QUADSPI registers against the working FreeRTOS build:
 *   (a) QUADSPI_CR.SSHIFT — the half-cycle sample shift the stock stm32_qspi driver forces off (its
 *       "regval |= 0x00" placeholder); restored by board patch 0002-quadspi-sample-shift.  Without
 *       it every quad read captures in the wrong window (parse fails even <=54 MHz).
 *   (b) DCR.CSHT — chip-select-high time between transactions.  Driver default is 1 cycle; Cube uses
 *       6 (CONFIG_STM32F7_QSPI_CSHT=6 in ove_board_defconfig.linux).  1 cycle (~9 ns) is too little
 *       N25Q deselect margin at 108 MHz — the SOLE DCR difference vs FreeRTOS, and why single reads
 *       corrupt worse than cached bursts (more CS toggles = more marginal transaction starts).
 * The N25Q's Volatile Config Register dummy field (bits [7:4]) MUST
 * equal the read's dummy count or quad reads return garbage; VCR is volatile so it is
 * reprogrammed every boot (read 0x85 / write-enable 0x06 / write 0x81). */
static void qspi_rootfs_memmap(void)
{
	struct qspi_dev_s *qspi = stm32f7_qspi_initialize(0);
	if (qspi == NULL)
		return;
	QSPI_SETMODE(qspi, QSPIDEV_MODE0);
	QSPI_SETBITS(qspi, 8);
	QSPI_SETFREQUENCY(qspi, 108000000); /* enter_memorymapped does not set the clock */

	struct qspi_cmdinfo_s c;
	uint8_t vcr = 0;
	c.flags = QSPICMD_READDATA;
	c.addrlen = 0;
	c.cmd = 0x85; /* READ VOLATILE CONFIG REGISTER */
	c.buflen = 1;
	c.addr = 0;
	c.buffer = &vcr;
	QSPI_COMMAND(qspi, &c);
	vcr = (uint8_t)((vcr & 0x0Fu) | (10u << 4)); /* dummy field [7:4] = 10 */
	c.flags = 0;
	c.cmd = 0x06; /* WRITE ENABLE */
	c.buflen = 0;
	c.buffer = NULL;
	QSPI_COMMAND(qspi, &c);
	c.flags = QSPICMD_WRITEDATA;
	c.cmd = 0x81; /* WRITE VOLATILE CONFIG REGISTER */
	c.buflen = 1;
	c.buffer = &vcr;
	QSPI_COMMAND(qspi, &c);

	struct qspi_meminfo_s m;
	m.flags = QSPIMEM_READ | QSPIMEM_QUADIO; /* instruction 1-line, address+data 4-line */
	m.addrlen = 3;				 /* 24-bit address (N25Q128) */
	m.dummies = 10;
	m.cmd = 0xEB; /* QUAD_INOUT_FAST_READ */
	m.buflen = 0;
	m.addr = 0;
	m.key = 0;
	m.buffer = NULL;
	/* Let the memory-mapped window answer across its whole 256 MiB (DCR.FSIZE = 27). A read
	 * above the 16 MiB device, beyond FSIZE, leaves the QUADSPI waiting forever and stalls
	 * every bus master; the M7 reads Normal memory speculatively, and privileged code sees the
	 * window above the flash region as Normal through the default map (ST AN4838/AN4760; ST
	 * support on the ST community). ST's guard is an MPU region making the window no-access, but
	 * every MPU region is in use, so instead the window answers: above the device the 24-bit
	 * address wraps to flash data. The controller is idle here, so DCR is writable. */
	volatile uint32_t *const dcr = (volatile uint32_t *)0xA0001004u;
	*dcr = (*dcr & ~(0x1Fu << 16)) | (27u << 16);
	stm32f7_qspi_enter_memorymapped(qspi, &m, 0 /* lpto: no auto-CS timeout */);
	/* 0x90000000..0x90FFFFFF now reads the N25Q read-only via 0xEB quad. */
}
#endif

#if defined(CONFIG_OVE_FB)
/* NuttX registers /dev/fb0 in board_late_initialize(). Its LTDC driver
 * centers the plane in the reserved region, so the region must fit the
 * plane exactly for the raw buffer to start at FB_BASE. */
#define FB_BASE OVE_MEMORY_SDRAM_START

#include <arch/board/board.h> /* BOARD_LTDC_WIDTH / BOARD_LTDC_HEIGHT */
#if !defined(CONFIG_BOARD_LATE_INITIALIZE) || !defined(CONFIG_VIDEO_FB) || \
	!defined(CONFIG_STM32F7_FMC) || !defined(CONFIG_STM32F7_LTDC)
#error "OVE_FB requires NuttX late board initialization, framebuffer, FMC and LTDC"
#endif
#if !defined(CONFIG_STM32F7_LTDC_L1_RGB565) || defined(CONFIG_STM32F7_LTDC_L2)
#error "OVE_FB requires a single RGB565 LTDC layer"
#endif
#ifndef OVE_DISPLAY_FORMAT_RGB565
#error "this framebuffer backend drives RGB565 only (board.yaml display.color_format)"
#endif
_Static_assert(BOARD_LTDC_WIDTH == OVE_DISPLAY_WIDTH && BOARD_LTDC_HEIGHT == OVE_DISPLAY_HEIGHT,
	       "board.yaml display size differs from NuttX's board.h LTDC panel");
_Static_assert(CONFIG_STM32F7_LTDC_FB_BASE == OVE_MEMORY_SDRAM_START,
	       "NuttX's LTDC framebuffer must sit at the start of board.yaml's SDRAM");
_Static_assert(CONFIG_STM32F7_LTDC_FB_SIZE ==
		       OVE_DISPLAY_WIDTH * OVE_DISPLAY_HEIGHT * OVE_DISPLAY_BPP,
	       "NuttX's LTDC reservation must exactly fit the framebuffer");

int ove_hal_fb_init(void)
{
	return OVE_OK; /* Assumes successful native framebuffer registration. */
}

void *ove_hal_fb_buffer(void)
{
	return (void *)FB_BASE;
}

int ove_hal_fb_get_info(struct ove_fb_info *info)
{
	info->width = OVE_DISPLAY_WIDTH;
	info->height = OVE_DISPLAY_HEIGHT;
	info->stride_bytes = OVE_DISPLAY_WIDTH * OVE_DISPLAY_BPP;
	info->fmt = OVE_FB_FMT_RGB565;
	info->smem_len = (uint32_t)OVE_DISPLAY_WIDTH * OVE_DISPLAY_HEIGHT * OVE_DISPLAY_BPP;
	return OVE_OK;
}

void ove_hal_fb_present(int x, int y, int w, int h)
{
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	/* LTDC scans continuously from non-cacheable SDRAM. The Linux
	 * personality keeps the first MiB outside its cacheable pool. */
}
#endif /* CONFIG_OVE_FB */

/* With OVE_BOARD enabled, ove_app_run calls this through ove_board_init
 * before ove_main can access I2C3 or parse the rootfs. */
int ove_hal_board_init(void)
{
#if defined(CONFIG_OVE_I2C)
	board_i2c3_register();
#endif
#if defined(CONFIG_OVE_LINUX_ROOTFS_QSPI)
	qspi_rootfs_memmap();
#endif
	return OVE_OK;
}
