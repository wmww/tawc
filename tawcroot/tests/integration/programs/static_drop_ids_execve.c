/* sshd's permanently_set_uid, then execve the identity checker:
 * 91 setresgid, 92 setgroups, 93 setresuid, 94 setuid(0) succeeded
 * (drop reversible), 95 execve returned. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)argc, (void)argv, (void)envp;
	static const unsigned int groups[1] = { 994 };
	static char path[] = "/bin/static_check_ids_exit42";
	static char *const nargv[] = { path, 0 }, *const nenvp[] = { 0 };
	if (sys(__NR_setresgid, 994, 994, 994)) return 91;
	if (sys(__NR_setgroups, 1, groups)) return 92;
	if (sys(__NR_setresuid, 994, 994, 994)) return 93;
	if (sys(__NR_setuid, 0) == 0) return 94;
	sys(__NR_execve, path, nargv, nenvp);
	return 95;
}
