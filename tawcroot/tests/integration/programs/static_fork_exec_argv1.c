/* Fork; the child execve's argv[1] with argv + 1 (bash's fork+exec);
 * the parent forwards the child's code. 70 clone, 71 wait4, 72 child
 * signaled, 73 argc < 2, 90 + min(errno, 60) child execve failed. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 73;
	static char *const nenvp[] = { 0 };
	long pid = fx_fork();
	if (pid < 0) return 70;
	if (pid == 0) fx_exit_errno(90, sys(__NR_execve, argv[1], argv + 1, nenvp));
	return fx_wait(pid);
}
