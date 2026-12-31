/*
 * NuttX QEMU test runner entry point.
 * Runs as a NuttX application (INIT_ENTRYPOINT) on MPS2-AN500.
 * NuttX provides the POSIX layer; backend modules use pthreads/mqueue/timers.
 */

#include "framework/ove_test.h"
#ifdef CONFIG_ARCH_SIM
#include <stdlib.h>
#else
#include "framework/semihosting_exit.h"
#endif
#include <stdio.h>
#ifndef CONFIG_OVE_ZERO_HEAP
#include <sys/mount.h>
#endif

/* Stub — tests exercise ove_app module without a real app entry point */
void ove_main(void)
{
}

int main(int argc, char *argv[])
{
	int failures = 0;

	(void)argc;
	(void)argv;

#ifndef CONFIG_OVE_ZERO_HEAP
	/* Both runners need a mounted filesystem for rename and file-backed NVS. */
	if (mount(NULL, "/tmp", "tmpfs", 0, NULL) != 0) {
		printf("WARN: tmpfs mount at /tmp failed\n");
	}
#endif

#define OVE_SUITE(name, label)               \
	printf("=== " label " Tests ===\n"); \
	failures += test_##name##_run();
#ifndef CONFIG_OVE_ZERO_HEAP
#define OVE_SUITE_FS(name, label) OVE_SUITE(fs_rename, "FS Rename")
#endif
#include "framework/suites.inc"

	printf("\n=== Summary: %d test group(s) had failures ===\n", failures);
#ifdef CONFIG_ARCH_SIM
	return failures ? 1 : 0;
#else
	semihosting_exit(failures ? 1 : 0);
#endif
}
