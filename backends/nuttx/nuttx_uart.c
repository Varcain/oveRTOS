/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove_config.h"

#ifdef CONFIG_OVE_UART

#include "ove/hal/hal_uart.h"
#include "ove_backend_common.h"

#include <fcntl.h>
#include <nuttx/fs/fs.h>
#include <unistd.h>
#include <termios.h>
#include <stdio.h>
#include <pthread.h>
#include <poll.h>

/* Forward declaration of the portable ISR push helper */
extern void ove_uart_rx_isr_push(ove_uart_t uart, const void *data, size_t len);

/* RX polling thread */
static void *nuttx_uart_rx_thread(void *arg)
{
	ove_uart_t uart = (ove_uart_t)arg;
	uint8_t buf[64];

	while (__atomic_load_n(&uart->running, __ATOMIC_ACQUIRE)) {
		struct pollfd pfd = {
			.fd = uart->fd,
			.events = POLLIN,
		};

		int ret = poll(&pfd, 1, 100);
		if (ret > 0 && (pfd.revents & POLLIN)) {
			ssize_t n = read(uart->fd, buf, sizeof(buf));
			if (n > 0)
				ove_uart_rx_isr_push(uart, buf, (size_t)n);
		}
	}
	return NULL;
}

static speed_t baud_to_speed(uint32_t baudrate)
{
	switch (baudrate) {
	case 9600:
		return B9600;
	case 19200:
		return B19200;
	case 38400:
		return B38400;
	case 57600:
		return B57600;
	case 115200:
		return B115200;
	default:
		return B115200;
	}
}

int ove_hal_uart_open(ove_uart_t uart, const struct ove_uart_cfg *cfg)
{
	char path[32];
	struct termios tty = {0};
	unsigned int port = cfg->instance;

#if defined(CONFIG_OVE_BOARD_STM32F746G_DISCO)
	if (port == 0)
		return OVE_ERR_BUSY;
	if (port != OVE_UART_DATA)
		return OVE_ERR_INVALID_PARAM;
#if !defined(CONFIG_USART1_SERIAL_CONSOLE) || !defined(CONFIG_STM32F7_USART1) || \
	!defined(CONFIG_STM32F7_USART6)
	return OVE_ERR_NOT_SUPPORTED;
#endif
	/* STM32 numbers enabled ports consecutively starting at USART1. */
	port = 1;
#ifdef CONFIG_STM32F7_USART2
	port++;
#endif
#ifdef CONFIG_STM32F7_USART3
	port++;
#endif
#ifdef CONFIG_STM32F7_UART4
	port++;
#endif
#ifdef CONFIG_STM32F7_UART5
	port++;
#endif
#elif defined(CONFIG_OVE_BOARD_QEMU_MPS2_AN500)
	switch (port) {
#ifdef CONFIG_CMSDK_UART0_SERIAL_CONSOLE
	case 0:
		return OVE_ERR_BUSY;
#endif
#ifdef CONFIG_CMSDK_UART1_SERIAL_CONSOLE
	case 1:
		return OVE_ERR_BUSY;
#endif
#ifdef CONFIG_CMSDK_UART2_SERIAL_CONSOLE
	case 2:
		return OVE_ERR_BUSY;
#endif
	default:
		break;
	}
#endif
	snprintf(path, sizeof(path), "/dev/ttyS%u", port);

	int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return OVE_ERR_INVALID_PARAM;

	if (tcgetattr(fd, &tty) != 0) {
		close(fd);
		return OVE_ERR_NOT_SUPPORTED;
	}

	cfmakeraw(&tty);

	speed_t spd = baud_to_speed(cfg->baudrate);
	cfsetispeed(&tty, spd);
	cfsetospeed(&tty, spd);

	tty.c_cflag &= ~CSIZE;
	switch (cfg->data_bits) {
	case 7:
		tty.c_cflag |= CS7;
		break;
	default:
		tty.c_cflag |= CS8;
		break;
	}

	if (cfg->parity != OVE_UART_PARITY_NONE) {
		tty.c_cflag |= PARENB;
		if (cfg->parity == OVE_UART_PARITY_ODD)
			tty.c_cflag |= PARODD;
	}

	if (cfg->stop_bits == OVE_UART_STOP_2)
		tty.c_cflag |= CSTOPB;

	tty.c_cflag |= CLOCAL | CREAD;

	if (tcsetattr(fd, TCSANOW, &tty) != 0) {
		close(fd);
		return OVE_ERR_NOT_SUPPORTED;
	}

	/* The RX pthread shares our descriptor table. TX callers in other
	 * task groups need the underlying file, since fd is group-local. */
	if (file_get(fd, &uart->file) < 0) {
		close(fd);
		return OVE_ERR_BUS_ERROR;
	}
	uart->fd = fd;
	__atomic_store_n(&uart->running, 0, __ATOMIC_RELAXED);
	return OVE_OK;
}

void ove_hal_uart_close(ove_uart_t uart)
{
	if (__atomic_exchange_n(&uart->running, 0, __ATOMIC_ACQ_REL) &&
	    pthread_join(uart->rx_thread, NULL) != 0)
		__builtin_trap();
	if (uart->fd >= 0) {
		file_put(uart->file);
		uart->file = NULL;
		close(uart->fd);
		uart->fd = -1;
	}
}

int ove_hal_uart_tx(ove_uart_t uart, const void *data, size_t len, uint64_t timeout_ns,
		    size_t *bytes_written)
{
	(void)timeout_ns;

	ssize_t n = file_write(uart->file, data, len);
	if (n < 0)
		return OVE_ERR_BUS_ERROR;

	if (bytes_written != NULL)
		*bytes_written = (size_t)n;
	return OVE_OK;
}

int ove_hal_uart_rx_enable(ove_uart_t uart)
{
	if (uart->fd < 0)
		return OVE_ERR_NOT_SUPPORTED;

	__atomic_store_n(&uart->running, 1, __ATOMIC_RELEASE);
	if (pthread_create(&uart->rx_thread, NULL, nuttx_uart_rx_thread, uart) != 0) {
		__atomic_store_n(&uart->running, 0, __ATOMIC_RELEASE);
		return OVE_ERR_NO_MEMORY;
	}
	return OVE_OK;
}

int ove_hal_uart_tx_flush(ove_uart_t uart)
{
	return file_ioctl(uart->file, TCDRN, 0UL) < 0 ? OVE_ERR_BUS_ERROR : OVE_OK;
}

#endif /* CONFIG_OVE_UART */
