/* Fork; the child creates argv[1] (its handler copies the path out of
 * the child's VM) and exits 42; the parent forwards the child's code.
 * 70 clone, 71 wait4, 72 child signaled, 73 argc < 2,
 * 90 + min(errno, 60) child open failed. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 73;
	long pid = fx_fork();
	if (pid < 0) return 70;
	if (pid == 0) {
		long fd = sys(__NR_openat, AT_FDCWD, argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd < 0) fx_exit_errno(90, fd);
		sys(__NR_close, fd);
		return 42;
	}
	return fx_wait(pid);
}
