/* argc/argv/envp/auxv as the loader synthesized them. Exit 99 argc != 3,
 * 98 argv[0] not absolute, 97 envp[0] missing or not "X...", 96 no
 * AT_RANDOM, else 100 + (AT_RANDOM[0] & 0x7f). */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	if (argc != 3) return 99;
	if (argv[0][0] != '/') return 98;
	if (!envp[0] || envp[0][0] != 'X') return 97;
	while (*envp) envp++;
	for (unsigned long *a = (unsigned long *)(envp + 1); a[0]; a += 2)
		if (a[0] == 25 /* AT_RANDOM */)
			return 100 + (*(unsigned char *)a[1] & 0x7f);
	return 96;
}
