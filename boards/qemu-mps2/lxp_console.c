/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Dedicated Linux-personality console for QEMU MPS2 boards. The engine owns
 * UART0, so QEMU connects this CMSDK UART1 transport to the terminal.
 */

#include "ove/hal/hal_lxp_console.h"

#include <stdint.h>

#include "ove/types.h"
#include "ove_config.h"

#if defined(CONFIG_OVE_BOARD_QEMU_MPS2_AN500) && defined(CONFIG_OVE_RTOS_FREERTOS)
#define OVE_LXP_UART_IRQ_RX 1
#include "FreeRTOS.h"
#include "board_desc.h"
#include "task.h"
#endif

#if defined(CONFIG_OVE_BOARD_QEMU_MPS2_AN500)
#define OVE_LXP_UART_BASE 0x40005000u
#elif defined(CONFIG_OVE_BOARD_QEMU_MPS2_AN521)
#define OVE_LXP_UART_BASE 0x50201000u
#else
#error "The CMSDK LXP console requires a supported QEMU MPS2 board"
#endif

#define OVE_LXP_UART_REG(offset) (*(volatile uint32_t *)(uintptr_t)(OVE_LXP_UART_BASE + (offset)))
#define OVE_LXP_UART_DATA OVE_LXP_UART_REG(0x00u)
#define OVE_LXP_UART_STATE OVE_LXP_UART_REG(0x04u)
#define OVE_LXP_UART_CTRL OVE_LXP_UART_REG(0x08u)
#define OVE_LXP_UART_INTSTATUS OVE_LXP_UART_REG(0x0cu)
#define OVE_LXP_UART_BAUDDIV OVE_LXP_UART_REG(0x10u)

#define OVE_LXP_UART_STATE_TXFULL (1u << 0)
#define OVE_LXP_UART_STATE_RXFULL (1u << 1)
#define OVE_LXP_UART_STATE_RXOVR (1u << 3)
#define OVE_LXP_UART_CTRL_TX_EN (1u << 0)
#define OVE_LXP_UART_CTRL_RX_EN (1u << 1)
#define OVE_LXP_UART_CTRL_RX_INTEN (1u << 3)
#define OVE_LXP_UART_INT_RX (1u << 1)

#if defined(OVE_LXP_UART_IRQ_RX)
/* UART1 RX is NVIC line 2 on MPS2-AN500 (TX is line 3). */
#define UART1_RX_IRQN 2u
#define NVIC_ISER0 (*(volatile uint32_t *)0xE000E100u)
#define NVIC_ICER0 (*(volatile uint32_t *)0xE000E180u)
#define NVIC_ICPR0 (*(volatile uint32_t *)0xE000E280u)
#define NVIC_IPR ((volatile uint8_t *)0xE000E400u)

#define OVE_LXP_RX_RING_SIZE OVE_SERIAL_CONSOLE_RX_BUFFER_SIZE
#define OVE_LXP_RX_RING_MASK (OVE_LXP_RX_RING_SIZE - 1u)
_Static_assert(OVE_LXP_RX_RING_SIZE > 1u && (OVE_LXP_RX_RING_SIZE & OVE_LXP_RX_RING_MASK) == 0u,
	       "UART1 RX ring size must be a power of two greater than one");

static uint8_t rx_ring[OVE_LXP_RX_RING_SIZE];
static uint32_t rx_head;
static uint32_t rx_tail;
static ove_console_ready_fn rx_ready_callback;
static const void *rx_ready_context;

void ove_hal_lxp_console_init(void)
{
	NVIC_ICER0 = 1u << UART1_RX_IRQN;
	OVE_LXP_UART_CTRL = 0u;
	__asm__ volatile("dsb\nisb" ::: "memory");

	while ((OVE_LXP_UART_STATE & OVE_LXP_UART_STATE_RXFULL) != 0u)
		(void)OVE_LXP_UART_DATA;

	__atomic_store_n(&rx_head, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&rx_tail, 0u, __ATOMIC_RELAXED);
	rx_ready_callback = NULL;
	rx_ready_context = NULL;

	/* CMSDK UART: BAUDDIV >= 16, clear stale RX state before enabling IRQ. */
	OVE_LXP_UART_BAUDDIV = 16u;
	OVE_LXP_UART_INTSTATUS = OVE_LXP_UART_INT_RX;
	OVE_LXP_UART_STATE = OVE_LXP_UART_STATE_RXOVR;
	NVIC_ICPR0 = 1u << UART1_RX_IRQN;

	enum {
		uart_rx_priority = (configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY + 1)
				   << (8 - configPRIO_BITS),
	};
	_Static_assert(uart_rx_priority > configMAX_SYSCALL_INTERRUPT_PRIORITY &&
			       uart_rx_priority <= configKERNEL_INTERRUPT_PRIORITY,
		       "UART1 RX priority must be below the syscall ceiling and fit the NVIC");
	NVIC_IPR[UART1_RX_IRQN] = uart_rx_priority;
	NVIC_ISER0 = 1u << UART1_RX_IRQN;
	OVE_LXP_UART_CTRL = OVE_LXP_UART_CTRL_TX_EN | OVE_LXP_UART_CTRL_RX_EN |
			    OVE_LXP_UART_CTRL_RX_INTEN;
}

int ove_hal_lxp_console_try_getchar(void)
{
	uint32_t tail = __atomic_load_n(&rx_tail, __ATOMIC_RELAXED);
	uint32_t head = __atomic_load_n(&rx_head, __ATOMIC_ACQUIRE);
	if (tail == head)
		return -1;
	int c = (int)rx_ring[tail];
	__atomic_store_n(&rx_tail, (tail + 1u) & OVE_LXP_RX_RING_MASK, __ATOMIC_RELEASE);
	return c;
}

int ove_hal_lxp_console_ready_events(void)
{
	return 1;
}

int ove_hal_lxp_console_set_ready_callback(ove_console_ready_fn callback, const void *context)
{
	taskENTER_CRITICAL();
	rx_ready_context = context;
	rx_ready_callback = callback;
	int pending = callback != NULL && __atomic_load_n(&rx_tail, __ATOMIC_RELAXED) !=
						  __atomic_load_n(&rx_head, __ATOMIC_ACQUIRE);
	taskEXIT_CRITICAL();
	if (pending)
		callback(context);
	return OVE_OK;
}

void UART1RX_IRQHandler(void)
{
	int published = 0;

	/* The RX interrupt latches until cleared; reading DATA lets QEMU hand
	 * over the next byte, possibly before this loop checks RXFULL again. */
	for (;;) {
		OVE_LXP_UART_INTSTATUS = OVE_LXP_UART_INT_RX;
		if ((OVE_LXP_UART_STATE & OVE_LXP_UART_STATE_RXFULL) == 0u)
			break;
		uint8_t c = (uint8_t)(OVE_LXP_UART_DATA & 0xffu);
		uint32_t head = __atomic_load_n(&rx_head, __ATOMIC_RELAXED);
		uint32_t next_head = (head + 1u) & OVE_LXP_RX_RING_MASK;
		if (next_head != __atomic_load_n(&rx_tail, __ATOMIC_ACQUIRE)) {
			rx_ring[head] = c;
			__atomic_store_n(&rx_head, next_head, __ATOMIC_RELEASE);
			published = 1;
		}
	}
	OVE_LXP_UART_STATE = OVE_LXP_UART_STATE_RXOVR;

	if (published && rx_ready_callback != NULL)
		rx_ready_callback(rx_ready_context);
}
#else
void ove_hal_lxp_console_init(void)
{
	/* CMSDK UART: BAUDDIV >= 16, TX enable | RX enable. */
	OVE_LXP_UART_BAUDDIV = 16u;
	OVE_LXP_UART_CTRL = OVE_LXP_UART_CTRL_TX_EN | OVE_LXP_UART_CTRL_RX_EN;
}

int ove_hal_lxp_console_try_getchar(void)
{
	return (OVE_LXP_UART_STATE & OVE_LXP_UART_STATE_RXFULL) != 0u
		       ? (int)(OVE_LXP_UART_DATA & 0xffu)
		       : -1;
}

int ove_hal_lxp_console_ready_events(void)
{
	return 0;
}

int ove_hal_lxp_console_set_ready_callback(ove_console_ready_fn callback, const void *context)
{
	(void)callback;
	(void)context;
	return OVE_ERR_NOT_SUPPORTED;
}
#endif

void ove_hal_lxp_console_putchar(int c)
{
	while ((OVE_LXP_UART_STATE & OVE_LXP_UART_STATE_TXFULL) != 0u) {
	}
	OVE_LXP_UART_DATA = (unsigned char)c;
}

void ove_hal_lxp_console_guest_write(const char *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == '\n')
			ove_hal_lxp_console_putchar('\r');
		ove_hal_lxp_console_putchar((unsigned char)buf[i]);
	}
}
