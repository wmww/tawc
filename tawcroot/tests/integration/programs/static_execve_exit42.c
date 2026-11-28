/* execve("/bin/static_exit42") through the SIGSYS handler; exit 42 is
 * the target's. If execve returns: 90 + min(errno, 60). */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)argc, (void)argv, (void)envp;
	static char path[] = "/bin/static_exit42";
	static char *const nargv[] = { path, 0 }, *const nenvp[] = { 0 };
	fx_exit_errno(90, sys(__NR_execve, path, nargv, nenvp));
}
