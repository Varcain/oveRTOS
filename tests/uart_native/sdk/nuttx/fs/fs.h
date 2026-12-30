/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <sys/types.h>

#define TCDRN 42
struct file {
	int refs;
};
int file_get(int fd, struct file **filep);
int file_put(struct file *filep);
ssize_t file_write(struct file *filep, const void *buf, size_t len);
int file_ioctl(struct file *filep, int req, ...);
