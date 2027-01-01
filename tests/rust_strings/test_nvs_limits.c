/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "ove/ove.h"
#include <assert.h>
#include <string.h>

#define STORE OVE_TEST_NVS_PREFIX ".v2"

static char expected[2 * OVE_NVS_KEY_BUFFER_SIZE + 4];
static unsigned calls, mkdirs, writes;
static unsigned parent = OVE_FS_TYPE_DIR;
static int mount_error, mkdir_error;

int ove_fs_stat(const char *path, struct ove_fs_stat *st)
{
	++calls;
	assert(strcmp(path, STORE) == 0);
	if (mount_error)
		return mount_error;
	st->type = parent;
	return parent ? OVE_OK : OVE_ERR_NOT_FOUND;
}

static int child_status(const char *path)
{
	++calls;
	/* No lookup, fallback or removal in the legacy directory. */
	assert(strcmp(path, expected) == 0);
	if (mount_error)
		return mount_error;
	return parent == OVE_FS_TYPE_DIR ? OVE_ERR_NOT_FOUND : OVE_ERR_NOT_DIR;
}

int ove_fs_open(ove_file_t *file, const char *path, int flags)
{
	int rc = child_status(path);
	if (rc == OVE_ERR_NOT_FOUND && (flags & OVE_FS_O_CREATE)) {
		*file = NULL;
		return OVE_OK;
	}
	return rc;
}
int ove_fs_size(ove_file_t file, size_t *size)
{
	(void)file;
	(void)size;
	return OVE_ERR_IO;
}
int ove_fs_read(ove_file_t file, void *data, size_t len, size_t *read)
{
	(void)file;
	(void)data;
	(void)len;
	(void)read;
	return OVE_ERR_IO;
}
int ove_fs_write(ove_file_t file, const void *data, size_t len, size_t *written)
{
	(void)file;
	(void)data;
	++writes;
	*written = len;
	return OVE_OK;
}
int ove_fs_close(ove_file_t file)
{
	(void)file;
	return OVE_OK;
}
int ove_fs_mkdir(const char *path)
{
	++calls;
	++mkdirs;
	assert(strcmp(path, STORE) == 0);
	assert(!parent && !mount_error);
	if (!mkdir_error)
		parent = OVE_FS_TYPE_DIR;
	return mkdir_error;
}
int ove_fs_unlink(const char *path)
{
	return child_status(path);
}

static void test_parent(void)
{
	strcpy(expected, STORE "/6761696E");
	parent = 0;
	assert(ove_nvs_read("gain", NULL, 0, NULL) == OVE_ERR_NOT_FOUND);
	assert(ove_nvs_erase_n("gain!", 4) == OVE_OK);
	assert(!mkdirs);
	mkdir_error = OVE_ERR_NO_SPACE;
	assert(ove_nvs_write("gain", "x", 1) == OVE_ERR_NO_SPACE);
	mkdir_error = OVE_OK;
	assert(ove_nvs_write_n("gain!", 4, "x", 1) == OVE_OK);
	assert(mkdirs == 2 && writes == 1);

	parent = OVE_FS_TYPE_FILE;
	assert(ove_nvs_read("gain", NULL, 0, NULL) == OVE_ERR_NOT_DIR);
	assert(ove_nvs_erase("gain") == OVE_ERR_NOT_DIR);
	assert(ove_nvs_write("gain", "x", 1) == OVE_ERR_NOT_DIR);
	mount_error = OVE_ERR_IO;
	assert(ove_nvs_read("gain", NULL, 0, NULL) == OVE_ERR_IO);
	assert(ove_nvs_erase("gain") == OVE_ERR_IO);
	assert(ove_nvs_write("gain", "x", 1) == OVE_ERR_IO);
	assert(mkdirs == 2 && writes == 1);
}

int main(void)
{
	const size_t prefix_len = sizeof(OVE_TEST_NVS_PREFIX) - 1;
	const size_t max = prefix_len + 2 < OVE_NVS_KEY_BUFFER_SIZE
				   ? OVE_NVS_KEY_BUFFER_SIZE - prefix_len - 2
				   : 0;
	assert(ove_nvs_key_max_len() == max);
	char key[OVE_NVS_KEY_BUFFER_SIZE];
	memset(key, 'k', sizeof(key));
	size_t len = 0;
	if (max) {
		strcpy(expected, STORE "/");
		for (size_t i = 0; i < max; ++i)
			strcat(expected, "6B");
		assert(ove_nvs_read_n(key, max, NULL, 0, &len) == OVE_ERR_NOT_FOUND);
		assert(calls);
		strcpy(expected, STORE "/4741494E");
		assert(ove_nvs_read_n("GAIN!", 4, NULL, 0, &len) == OVE_ERR_NOT_FOUND);
		assert(ove_nvs_erase("GAIN") == OVE_OK);
		strcpy(expected, STORE "/6761696E2E");
		assert(ove_nvs_read("gain.", NULL, 0, &len) == OVE_ERR_NOT_FOUND);
		assert(ove_nvs_erase_n("gain.!", 5) == OVE_OK);
	}
	unsigned before = calls;
	assert(ove_nvs_read_n(key, max + 1, NULL, 0, &len) == OVE_ERR_INVALID_PARAM);
	assert(ove_nvs_write_n(key, max + 1, NULL, 0) == OVE_ERR_INVALID_PARAM);
	assert(ove_nvs_erase_n(key, max + 1) == OVE_ERR_INVALID_PARAM);
	key[0] = '.';
	assert(ove_nvs_read_n(key, 1, NULL, 0, &len) == OVE_ERR_INVALID_PARAM);
	key[0] = 0;
	assert(ove_nvs_read_n(key, 1, NULL, 0, &len) == OVE_ERR_INVALID_PARAM);
	assert(calls == before);
	if (max)
		test_parent();
	return 0;
}
