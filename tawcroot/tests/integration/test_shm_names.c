/* POSIX /dev/shm names across processes, through the IPC broker
 * (programs/static_shm_names.c). Each case runs natively (host only;
 * Android has no /dev/shm) and under production tawcroot, both must
 * exit 42. */

#include <cleat/test.h>

#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <unistd.h>

#include "rootfs_helpers.h"

#ifndef TAWCROOT_TEST_TMPDIR
# define TAWCROOT_TEST_TMPDIR "/tmp"
#endif

#define FAKE_ROOTFS TAWCROOT_TEST_TMPDIR "/tawcroot-test-rootfs-shm-names"

static bool g_built;

static bool build_rootfs(void)
{
	if (g_built) return true;
	static const char *const bins[] = {
		TAWCROOT_STATIC_SHM_NAMES_BIN, NULL,
	};
	rh_rmrf(FAKE_ROOTFS);
	g_built = rh_build_rootfs(FAKE_ROOTFS, bins);
	return g_built;
}

/* The fixture's names are fixed and the host's /dev/shm is shared, so
 * suites of other checkouts take turns, and whoever holds the lock may
 * clear what a killed run left. */
static int run_native(const char *c)
{
	static const char *const names[] = {
		"tw-cross", "tw-l1", "tw-l2", "tw-l3", "sem.tw-tmp",
		"sem.tw-final", "tw-ro", "tw-sh", "tw-st",
	};
	char p[64];
	snprintf(p, sizeof p, "/tmp/tawcroot-native-shm-%d.lock", (int)getuid());
	int lock = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lock < 0 || flock(lock, LOCK_EX) != 0) return -1;
	for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
		snprintf(p, sizeof p, "/dev/shm/%s", names[i]);
		unlink(p);
	}
	const char *args[] = { c, TAWCROOT_STATIC_SHM_NAMES_BIN, NULL };
	int rv = rh_run(TAWCROOT_STATIC_SHM_NAMES_BIN, args);
	close(lock);
	return rv;
}

static int run_tawcroot(const char *c)
{
	const char *args[] = { "-r", FAKE_ROOTFS, "--",
			       "/bin/static_shm_names", c,
			       "/bin/static_shm_names", NULL };
	return rh_run(TAWCROOT_PROD_BIN, args);
}

#if defined(__ANDROID__)
# define NATIVE_EQ(c) ((void)0)
#else
# define NATIVE_EQ(c) test_int_eq(run_native(c), 42)
#endif

#define CASE(c)                                     \
	test(shm_names_##c)                         \
	{                                           \
		test_true(build_rootfs());          \
		NATIVE_EQ(#c);                      \
		test_int_eq(run_tawcroot(#c), 42);  \
	}

CASE(cross)
CASE(link_rename)
CASE(semopen)
CASE(ro_reopen)
CASE(ro_shared)
CASE(stat)
