/* Re-exec self via /proc/self/exe (busybox applets): the handler must
 * substitute the guest exe. argc 1: exec with {path, "again"};
 * argc >= 2: exit 42. execve error: 90 + min(errno, 60). */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)argv, (void)envp;
	if (argc >= 2) return 42;
	static char path[] = "/proc/self/exe", again[] = "again";
	static char *const nargv[] = { path, again, 0 }, *const nenvp[] = { 0 };
	fx_exit_errno(90, sys(__NR_execve, path, nargv, nenvp));
}
