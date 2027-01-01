#include "../framework/ove_test.hpp"
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <unistd.h>

/* The host POSIX backend lacks the zero-heap open and close entry points. */
#ifndef CONFIG_OVE_ZERO_HEAP

/* Use real temp files — the posix backend's mount is a no-op,
   so paths must be valid on the host filesystem. */
static char s_tmpdir[] = "/tmp/ove_cppfs_XXXXXX";
static bool s_tmpdir_created = false;

static void ensure_tmpdir(void)
{
	if (!s_tmpdir_created) {
		/* mkdtemp modifies in-place */
		char *r = mkdtemp(s_tmpdir);
		(void)r;
		s_tmpdir_created = true;
	}
}

static void tmppath(char *buf, size_t len, const char *name)
{
	snprintf(buf, len, "%s/%s", s_tmpdir, name);
}

static void test_cpp_fs_mount_unmount(void **state)
{
	(void)state;
	assert_true(ove::fs::mount("/dev/test", "/").has_value());
	ove::fs::unmount("/");
}

static void test_cpp_fs_file_open_close(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	char path[256];
	tmppath(path, sizeof(path), "test.txt");

	{
		ove::File f;
		assert_true(f.open(path, OVE_FS_O_CREATE | OVE_FS_O_WRITE).has_value());
		assert_true(f.valid());
	} /* File closed via RAII before unmount */

	ove::fs::unmount("/");
}

static void test_cpp_fs_file_write_read(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	char path[256];
	tmppath(path, sizeof(path), "rw.txt");

	{
		ove::File f;
		(void)f.open(path, OVE_FS_O_CREATE | OVE_FS_O_WRITE);
		const char *msg = "hello";
		auto w = f.write(msg, 5);
		assert_true(w.has_value());
		assert_int_equal(*w, 5);
	}

	{
		ove::File f;
		(void)f.open(path, OVE_FS_O_READ);
		char buf[16] = {};
		auto r = f.read(buf, sizeof(buf));
		assert_true(r.has_value());
		assert_int_equal(*r, 5);
		assert_memory_equal(buf, "hello", 5);
	}

	ove::fs::unmount("/");
}

static void test_cpp_fs_file_seek_tell(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	char path[256];
	tmppath(path, sizeof(path), "seek.txt");

	{
		ove::File f;
		(void)f.open(path, OVE_FS_O_CREATE | OVE_FS_O_WRITE | OVE_FS_O_READ);
		const char *data = "abcdef";
		(void)f.write(data, 6);

		assert_true(f.seek(0, OVE_FS_SEEK_SET).has_value());
		assert_int_equal(f.tell(), 0);

		(void)f.seek(3, OVE_FS_SEEK_SET);
		assert_int_equal(f.tell(), 3);
	}

	ove::fs::unmount("/");
}

static void test_cpp_fs_file_size(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	char path[256];
	tmppath(path, sizeof(path), "sz.txt");

	{
		ove::File f;
		(void)f.open(path, OVE_FS_O_CREATE | OVE_FS_O_WRITE);
		const char *data = "12345";
		(void)f.write(data, 5);

		auto sz = f.size();
		assert_true(sz.has_value());
		assert_int_equal(*sz, 5);
	}

	ove::fs::unmount("/");
}

static void test_cpp_fs_dir_open_readdir(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	ove::Dir d;
	assert_true(d.open(s_tmpdir).has_value());
	assert_true(d.valid());

	struct ove_dirent entry;
	/* readdir may return true (got entry), false (EOF), or error. */
	(void)d.readdir(&entry);

	ove::fs::unmount("/");
}

static void test_cpp_fs_unlink_rename(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	char delpath[256], oldpath[256], newpath[256];
	tmppath(delpath, sizeof(delpath), "del.txt");
	tmppath(oldpath, sizeof(oldpath), "old.txt");
	tmppath(newpath, sizeof(newpath), "new.txt");

	{
		ove::File f;
		(void)f.open(delpath, OVE_FS_O_CREATE | OVE_FS_O_WRITE);
	}

	assert_true(ove::fs::unlink(delpath).has_value());

	{
		ove::File f;
		(void)f.open(oldpath, OVE_FS_O_CREATE | OVE_FS_O_WRITE);
	}

	assert_true(ove::fs::rename(oldpath, newpath).has_value());

	ove::fs::unmount("/");
}

static void test_cpp_fs_file_raii_destroy(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	char path[256];
	tmppath(path, sizeof(path), "raii.txt");

	{
		ove::File f;
		(void)f.open(path, OVE_FS_O_CREATE | OVE_FS_O_WRITE);
	}
	ove::fs::unmount("/");
}

static void test_cpp_fs_file_move_construct(void **state)
{
	(void)state;
	ensure_tmpdir();
	(void)ove::fs::mount("/dev/test", "/");

	char path[256];
	tmppath(path, sizeof(path), "mv.txt");

	ove::File a;
	(void)a.open(path, OVE_FS_O_CREATE | OVE_FS_O_WRITE);
	assert_true(a.valid());

	ove::File b(std::move(a));
	assert_true(b.valid());
	assert_false(a.valid());

	ove::fs::unmount("/");
}

static void test_cpp_fs_file_reopen(void **state)
{
	(void)state;
	ensure_tmpdir();
	char path[256], other[256];
	tmppath(path, sizeof(path), "original.txt");
	tmppath(other, sizeof(other), "other.txt");
	const auto busy = std::unexpected(ove::Error::Busy);
	const int create = OVE_FS_O_CREATE | OVE_FS_O_WRITE;

	ove::File file, dest;
	assert_true(file.open(path, create | OVE_FS_O_READ).has_value());
	const auto original = file.handle();
	assert_true(file.write("ab", 2) == 2u);
	assert_true(file.seek(1, OVE_FS_SEEK_SET).has_value());
	assert_true(file.open(other, create) == busy);
	assert_true(access(other, F_OK) != 0);
	assert_true(file.open(nullptr, OVE_FS_O_READ) == busy);
	assert_ptr_equal(file.handle(), original);
	assert_int_equal(file.tell(), 1);

	assert_true(dest.open(other, create).has_value());
	dest = std::move(file);
	assert_false(file.valid());
	assert_ptr_equal(dest.handle(), original);
	char c = 0;
	assert_true(dest.read(&c, 1) == 1u);
	assert_int_equal(c, 'b');
	dest.close();
	assert_true(dest.open(other, OVE_FS_O_READ).has_value());
	assert_true(file.open(path, OVE_FS_O_READ).has_value());
	dest.close();
	file.close();
	assert_true(ove::fs::unlink(other).has_value());
	assert_true(ove::fs::unlink(path).has_value());
}

static void test_cpp_fs_dir_reopen(void **state)
{
	(void)state;
	ensure_tmpdir();
	char path[256];
	tmppath(path, sizeof(path), "original");
	assert_true(ove::fs::mkdir(path).has_value());
	const auto busy = std::unexpected(ove::Error::Busy);

	ove::Dir dir, dest;
	assert_true(dir.open(path).has_value());
	const auto original = dir.handle();
	struct ove_dirent entry;
	for (;;) {
		auto next = dir.readdir(&entry);
		assert_true(next.has_value());
		if (!*next)
			break;
	}
	assert_true(dir.open(s_tmpdir) == busy);
	assert_true(dir.open(nullptr) == busy);
	assert_ptr_equal(dir.handle(), original);

	assert_true(dest.open(s_tmpdir).has_value());
	dest = std::move(dir);
	assert_false(dir.valid());
	assert_ptr_equal(dest.handle(), original);
	assert_true(dest.readdir(&entry) == false);
	dest.close();
	assert_true(dest.open(s_tmpdir).has_value());
	assert_true(dest.readdir(&entry) == true);
	assert_true(dir.open(path).has_value());
	dest.close();
	dir.close();
	assert_true(ove::fs::rmdir(path).has_value());
}

#endif /* !CONFIG_OVE_ZERO_HEAP */

static void test_cpp_fs_not_copyable(void **state)
{
	(void)state;
	static_assert(!std::is_copy_constructible<ove::File>::value,
		      "File must not be copy constructible");
	static_assert(!std::is_copy_assignable<ove::File>::value,
		      "File must not be copy assignable");
	static_assert(!std::is_copy_constructible<ove::Dir>::value,
		      "Dir must not be copy constructible");
	static_assert(!std::is_copy_assignable<ove::Dir>::value, "Dir must not be copy assignable");
}

int test_cpp_fs_run(void)
{
	const struct CMUnitTest tests[] = {
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_cpp_fs_mount_unmount),
		cmocka_unit_test(test_cpp_fs_file_open_close),
		cmocka_unit_test(test_cpp_fs_file_write_read),
		cmocka_unit_test(test_cpp_fs_file_seek_tell),
		cmocka_unit_test(test_cpp_fs_file_size),
		cmocka_unit_test(test_cpp_fs_dir_open_readdir),
		cmocka_unit_test(test_cpp_fs_unlink_rename),
		cmocka_unit_test(test_cpp_fs_file_raii_destroy),
		cmocka_unit_test(test_cpp_fs_file_move_construct),
		cmocka_unit_test(test_cpp_fs_file_reopen),
		cmocka_unit_test(test_cpp_fs_dir_reopen),
#endif
		cmocka_unit_test(test_cpp_fs_not_copyable),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
