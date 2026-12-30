/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */

#include "ove/uart.h"
#include <errno.h>
#include <fcntl.h>
#include <nuttx/fs/fs.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>

static int failed, opens, closes, running, writes, drains;
static enum { GET_ATTR, SET_ATTR, GET_FILE, CREATE, SUCCESS } stage;
static struct file device;
static struct ove_uart_cfg cfg = {
	.instance = OVE_UART_DATA, .baudrate = 115200, .data_bits = 8, .rx_buf_size = 8};

#define CHECK(expr)                                                   \
	do {                                                          \
		if (!(expr)) {                                        \
			fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
			failed = 1;                                   \
		}                                                     \
	} while (0)

int test_open(const char *path, int flags, ...)
{
	CHECK(strcmp(path, "/dev/ttyS1") == 0);
	CHECK(flags & O_CLOEXEC);
	opens++;
	return 17;
}

int test_close(int fd)
{
	CHECK(fd == 17 && !running);
	closes++;
	return 0;
}

int test_get(int fd, struct termios *tty)
{
	memset(tty, 0, sizeof(*tty));
	return stage == GET_ATTR ? -1 : 0;
}

int test_set(int fd, int action, const struct termios *tty)
{
	return stage == SET_ATTR ? -1 : 0;
}

int file_get(int fd, struct file **filep)
{
	CHECK(fd == 17);
	if (stage == GET_FILE)
		return -EBADF;
	*filep = &device;
	device.refs++;
	return 0;
}

int file_put(struct file *filep)
{
	CHECK(!running && filep == &device && device.refs == 1);
	device.refs--;
	return 0;
}

int test_create(pthread_t *thread, const pthread_attr_t *attr, void *(*entry)(void *), void *arg)
{
	if (stage == CREATE)
		return EAGAIN;
	running = 1;
	return 0;
}

int test_join(pthread_t thread, void **result)
{
	ove_uart_t other = NULL;
	ove_uart_storage_t storage = {0};
	uint8_t buf[8];
	CHECK(running && device.refs == 1 && opens == closes + 1);
	CHECK(ove_uart_init(&other, &storage, buf, &cfg) == OVE_ERR_BUSY);
	running = 0;
	return 0;
}

/* The calling task's descriptor 17 belongs to a different device. */
ssize_t test_write(int fd, const void *buf, size_t len)
{
	CHECK(0);
	return -1;
}

int test_drain(int fd)
{
	CHECK(0);
	return -1;
}

ssize_t file_write(struct file *filep, const void *buf, size_t len)
{
	CHECK(filep == &device && device.refs == 1 && running);
	writes++;
	return len;
}

int file_ioctl(struct file *filep, int req, ...)
{
	CHECK(filep == &device && device.refs == 1 && running && req == TCDRN);
	return ++drains == 2 ? -EIO : 0;
}

int main(void)
{
	ove_uart_storage_t storage = {0};
	ove_uart_t uart = NULL;
	uint8_t buf[8];
	cfg.instance = 0;
	CHECK(ove_uart_init(&uart, &storage, buf, &cfg) == OVE_ERR_BUSY);
	cfg.instance = 6;
	CHECK(ove_uart_init(&uart, &storage, buf, &cfg) == OVE_ERR_INVALID_PARAM);
	CHECK(!opens && !uart);
	cfg.instance = OVE_UART_DATA;
	for (stage = GET_ATTR; stage < SUCCESS; stage++) {
		CHECK(ove_uart_init(&uart, &storage, buf, &cfg) != OVE_OK);
		CHECK(!uart && !running && !device.refs && opens == closes);
		if (uart) {
			ove_uart_deinit(uart);
			uart = NULL;
		}
	}
	for (int i = 0; i < 2; i++) {
		CHECK(ove_uart_init(&uart, &storage, buf, &cfg) == OVE_OK);
		CHECK(ove_uart_write(uart, "X", 1, 0, NULL) == OVE_OK);
		CHECK(ove_uart_flush(uart) == (i ? OVE_ERR_BUS_ERROR : OVE_OK));
		ove_uart_deinit(uart);
		CHECK(!running && !device.refs && opens == closes);
	}
	CHECK(opens == 6 && writes == 2 && drains == 2);
	return failed;
}
