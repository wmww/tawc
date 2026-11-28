/* static_fork_exec_argv1, but the child first closes fds 1000..1003
 * (the BPF close fast path) and close_range(0, ~0u) (emulated; outer-
 * trapped below API 34) — gpgme's pre-exec hygiene. Same exit key. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 73;
	static char *const nenvp[] = { 0 };
	long pid = fx_fork();
	if (pid < 0) return 70;
	if (pid == 0) {
		for (int fd = 1000; fd <= 1003; fd++) sys(__NR_close, fd);
		sys(__NR_close_range, 0, ~0U, 0);
		fx_exit_errno(90, sys(__NR_execve, argv[1], argv + 1, nenvp));
	}
	return fx_wait(pid);
}
