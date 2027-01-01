/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/nvs.h"
#include "ove/fs.h"
#include "ove_backend_common.h"
#include <stdbool.h>
#include <string.h>

#ifndef OVE_NVS_FS_DIR
#define OVE_NVS_FS_DIR "/nvs"
#endif
#define NVS_DIR OVE_NVS_FS_DIR ".v2"

size_t ove_nvs_key_max_len(void)
{
	const size_t prefix = sizeof(OVE_NVS_FS_DIR) - 1;
	return prefix + 2 < OVE_NVS_KEY_BUFFER_SIZE ? OVE_NVS_KEY_BUFFER_SIZE - prefix - 2 : 0;
}

static int nvs_make_path(char *buf, size_t buf_len, const char *key, size_t key_len)
{
	static const char hex[] = "0123456789ABCDEF";
	const size_t prefix = sizeof(NVS_DIR "/") - 1;
	if (key_len > ove_nvs_key_max_len() || !ove_nvs_key_is_valid_n(key, key_len) ||
	    prefix + 2 * key_len >= buf_len)
		return OVE_ERR_INVALID_PARAM;
	/* FAT can fold case and strip trailing dots from raw key names. */
	memcpy(buf, NVS_DIR "/", prefix);
	buf += prefix;
	for (size_t i = 0; i < key_len; ++i) {
		unsigned char byte = (unsigned char)key[i];
		*buf++ = hex[byte >> 4];
		*buf++ = hex[byte & 15];
	}
	*buf = 0;
	return OVE_OK;
}

static int nvs_dir_status(void)
{
	struct ove_fs_stat st;
	int ret = ove_fs_stat(NVS_DIR, &st);
	if (ret != OVE_OK)
		return ret;
	return st.type == OVE_FS_TYPE_DIR ? OVE_OK : OVE_ERR_NOT_DIR;
}

/* NuttX FAT also reports NOT_DIR for a missing intermediate directory.
 * Only a write can repair that failure and request a retry with OVE_OK. */
static int nvs_child_error(int error, bool writing)
{
	if (error != OVE_ERR_NOT_DIR && error != OVE_ERR_NOT_FOUND)
		return error;
	int ret = nvs_dir_status();
	if (ret == OVE_OK)
		return error;
	if (ret != OVE_ERR_NOT_FOUND || !writing)
		return ret;
	ret = ove_fs_mkdir(NVS_DIR);
	return ret == OVE_ERR_ALREADY_EXISTS ? nvs_dir_status() : ret;
}

int ove_nvs_init(void)
{
	/* The volume may not be mounted yet; the first write creates the
	 * directory. */
	return OVE_OK;
}

void ove_nvs_deinit(void)
{
}

int ove_nvs_read_n(const char *key, size_t key_len, void *buf, size_t buf_len, size_t *out_len)
{
	char path[OVE_FS_PATH_MAX];
	ove_file_t f;
	size_t size = 0;

	if (buf == NULL && buf_len != 0) {
		return OVE_ERR_INVALID_PARAM;
	}
	int ret = nvs_make_path(path, sizeof(path), key, key_len);
	if (ret != OVE_OK) {
		return ret;
	}
	ret = ove_fs_open(&f, path, OVE_FS_O_READ);
	if (ret != OVE_OK) {
		return nvs_child_error(ret, false);
	}

	ret = ove_fs_size(f, &size);
	size_t to_read = size < buf_len ? size : buf_len;
	if (ret == OVE_OK && to_read != 0) {
		size_t bytes_read = 0;
		ret = ove_fs_read(f, buf, to_read, &bytes_read);
		if (ret == OVE_OK && bytes_read != to_read) {
			ret = OVE_ERR_IO;
		}
	}
	(void)ove_fs_close(f);

	/* The stored length, not the copied one: callers detect truncation
	 * and size-query with (NULL, 0). */
	if (ret == OVE_OK && out_len != NULL) {
		*out_len = size;
	}
	return ret;
}

int ove_nvs_write_n(const char *key, size_t key_len, const void *data, size_t len)
{
	char path[OVE_FS_PATH_MAX];
	ove_file_t f;
	const int flags = OVE_FS_O_WRITE | OVE_FS_O_CREATE | OVE_FS_O_TRUNC;

	if (data == NULL && len != 0) {
		return OVE_ERR_INVALID_PARAM;
	}
	int ret = nvs_make_path(path, sizeof(path), key, key_len);
	if (ret != OVE_OK) {
		return ret;
	}
	ret = ove_fs_open(&f, path, flags);
	if (ret != OVE_OK) {
		ret = nvs_child_error(ret, true);
		if (ret == OVE_OK)
			ret = ove_fs_open(&f, path, flags);
	}
	if (ret != OVE_OK) {
		return ret;
	}

	size_t bytes_written = len;
	if (len != 0) {
		ret = ove_fs_write(f, data, len, &bytes_written);
	}
	/* Closing commits the data, so its result counts too. */
	int close_ret = ove_fs_close(f);
	if (ret != OVE_OK) {
		return ret;
	}
	/* A short write (medium full) must not pass as success. */
	if (bytes_written != len) {
		return OVE_ERR_NO_MEMORY;
	}
	return close_ret;
}

int ove_nvs_erase_n(const char *key, size_t key_len)
{
	char path[OVE_FS_PATH_MAX];

	int ret = nvs_make_path(path, sizeof(path), key, key_len);
	if (ret != OVE_OK) {
		return ret;
	}
	ret = ove_fs_unlink(path);
	if (ret != OVE_OK)
		ret = nvs_child_error(ret, false);
	/* Erasing a key that is not stored has no effect. */
	return ret == OVE_ERR_NOT_FOUND ? OVE_OK : ret;
}

int ove_nvs_read(const char *key, void *buf, size_t len, size_t *out_len)
{
	return key ? ove_nvs_read_n(key, strlen(key), buf, len, out_len) : OVE_ERR_INVALID_PARAM;
}
int ove_nvs_write(const char *key, const void *data, size_t len)
{
	return key ? ove_nvs_write_n(key, strlen(key), data, len) : OVE_ERR_INVALID_PARAM;
}
int ove_nvs_erase(const char *key)
{
	return key ? ove_nvs_erase_n(key, strlen(key)) : OVE_ERR_INVALID_PARAM;
}
