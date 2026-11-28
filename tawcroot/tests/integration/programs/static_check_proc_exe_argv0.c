/* Exit 42 iff readlink(/proc/self/exe) == argv[0]: after a fork-child
 * execve the link must name the new image, not the parent's (Firefox
 * libxul regression). 91 readlink failed, 92 empty, 93 no argv[0],
 * 95 mismatch. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 1) return 93;
	static char buf[1025];
	long n = sys(__NR_readlinkat, AT_FDCWD, "/proc/self/exe", buf, 1024);
	if (n < 0) return 91;
	if (n == 0) return 92;
	buf[n] = 0;
	return fx_streq(buf, argv[0]) ? 42 : 95;
}
