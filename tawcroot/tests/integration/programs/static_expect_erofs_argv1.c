/* open(argv[1], O_WRONLY|O_CREAT|O_TRUNC) inside an RO bind must be
 * EROFS. 42 EROFS, 200 argc < 2, 202 open succeeded, 203 other errno. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 200;
	long fd = fx_open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd == -30 /* EROFS */) return 42;
	return fd >= 0 ? 202 : 203;
}
