/* Every io_uring syscall must be ENOSYS, ring fd or not. 42 all denied,
 * 91 setup, 92 enter, 93 register. */
#include "fixture.h"

int fixture(int argc, char **argv, char **envp)
{
	(void)argc, (void)argv, (void)envp;
	if (sys(__NR_io_uring_setup, 0, 0) != -38) return 91;
	if (sys(__NR_io_uring_enter, 99999) != -38) return 92;
	if (sys(__NR_io_uring_register, 99999) != -38) return 93;
	return 42;
}
