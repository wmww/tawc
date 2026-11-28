/* getdents64 of /proc/self/fd must not list tawcroot's rootfs fd 1000
 * (glibc closefrom fallback spins otherwise). 42 hidden, 91 open
 * failed, 92 getdents64 failed, 93 empty, 95 "1000" listed. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)argc, (void)argv, (void)envp;
	static char buf[4096];
	long fd = sys(__NR_openat, AT_FDCWD, "/proc/self/fd", O_DIRECTORY);
	if (fd < 0) return 91;
	long n = sys(__NR_getdents64, fd, buf, sizeof buf);
	if (n < 0) return 92;
	if (n == 0) return 93;
	for (long i = 0; i + 5 <= n; i++)
		if (fx_streq(buf + i, "1000")) return 95;
	return 42;
}
