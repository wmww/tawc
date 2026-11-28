/* Re-exec self via /proc/self/exe (busybox applets): the handler must
 * exec the guest exe. argv[1] picks the spelling: none or "plain"
 * execve("/proc/self/exe"), "link" a symlink to it (argv[3]), "dirfd"
 * execveat(open("/proc/self"), "exe"). The re-exec'd image gets
 * {path, "again", expect} and exits 42, iff readlink(/proc/self/exe)
 * == argv[2] when given (95 otherwise). execve error: 90 + min(errno,
 * 60). */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc >= 2 && fx_streq(argv[1], "again")) {
		if (argc < 3) return 42;
		static char buf[1025];
		long n = sys(__NR_readlinkat, AT_FDCWD, "/proc/self/exe", buf,
			     1024);
		if (n <= 0) return 91;
		buf[n] = 0;
		return fx_streq(buf, argv[2]) ? 42 : 95;
	}
	static char path[] = "/proc/self/exe", again[] = "again";
	char *mode = argc >= 2 ? argv[1] : "plain";
	char *expect = argc >= 3 ? argv[2] : 0;
	char *const nargv[] = { path, again, expect, 0 }, *const nenvp[] = { 0 };
	if (fx_streq(mode, "link") && argc >= 4)
		fx_exit_errno(90, sys(__NR_execve, argv[3], nargv, nenvp));
	if (fx_streq(mode, "dirfd")) {
		long d = fx_open("/proc/self", O_PATH | O_DIRECTORY, 0);
		if (d < 0) fx_exit_errno(90, d);
		fx_exit_errno(90, sys(__NR_execveat, d, "exe", nargv, nenvp,
				      0));
	}
	fx_exit_errno(90, sys(__NR_execve, path, nargv, nenvp));
}
