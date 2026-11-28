/* Legacy getdents(2) (x86_64 NR 78) of /proc/self/fd: records must be
 * linux_dirent layout ('.' first, d_name at offset 18) with fd 1000
 * hidden. 42 ok, 91 open failed, 92 getdents failed, 93 empty,
 * 94 not legacy layout, 95 "1000" listed. aarch64 has no legacy
 * getdents: 96. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)argc, (void)argv, (void)envp;
#if defined(__NR_getdents)
	static char buf[4096];
	long fd = sys(__NR_openat, AT_FDCWD, "/proc/self/fd", O_DIRECTORY);
	if (fd < 0) return 91;
	long n = sys(__NR_getdents, fd, buf, sizeof buf);
	if (n < 0) return 92;
	if (n == 0) return 93;
	if (buf[18] != '.') return 94;
	for (long i = 0; i + 5 <= n; i++)
		if (fx_streq(buf + i, "1000")) return 95;
	return 42;
#else
	return 96;
#endif
}
