/* open(argv[1], O_WRONLY|O_CREAT|O_TRUNC, 0600): a marker file.
 * 0 created, 200 argc < 2, 201 open failed. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 200;
	return fx_open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0600) < 0 ? 201 : 0;
}
