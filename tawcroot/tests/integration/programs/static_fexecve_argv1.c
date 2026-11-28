/* fexecve shape: open(argv[1], O_PATH|O_CLOEXEC), then
 * execveat(fd, "", argv + 1, {}, AT_EMPTY_PATH). 73 argc < 2,
 * 70 + min(errno, 20) open failed, 90 + min(errno, 60) exec failed. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 73;
	static char *const nenvp[] = { 0 };
	long fd = sys(__NR_openat, AT_FDCWD, argv[1], O_PATH | O_CLOEXEC);
	if (fd < 0) return 70 + (int)(-fd > 20 ? 20 : -fd);
	fx_exit_errno(90, sys(__NR_execveat, fd, "", argv + 1, nenvp,
			      AT_EMPTY_PATH));
}
