/* open(argv[1], O_RDONLY). 0 opened, 200 argc < 2, 201 open failed. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 200;
	return fx_open(argv[1], 0, 0) < 0 ? 201 : 0;
}
