/* Exit 42 iff the virtual identity is uid/euid/gid/egid 994 with groups
 * exactly {994} (exec target of static_drop_ids_execve). 43 getuid,
 * 44 geteuid, 45 getgid, 46 getegid, 47 getgroups. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)argc, (void)argv, (void)envp;
	if (sys(__NR_getuid) != 994) return 43;
	if (sys(__NR_geteuid) != 994) return 44;
	if (sys(__NR_getgid) != 994) return 45;
	if (sys(__NR_getegid) != 994) return 46;
	unsigned int groups[32];
	if (sys(__NR_getgroups, 32, groups) != 1 || groups[0] != 994) return 47;
	return 42;
}
