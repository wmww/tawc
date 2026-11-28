/* A CLONE_VM child that execs (vfork, posix_spawn) never runs any
 * cleanup in the memory it shares with its parent. Whatever per-thread
 * state its traps record under its tid must not outlive the exec. */

#include <cleat/test.h>
#include <cleat/subproc.h>

#include <limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rootfs_helpers.h"

#ifndef TAWCROOT_TEST_TMPDIR
# define TAWCROOT_TEST_TMPDIR "/tmp"
#endif

test(spawn_children_leave_no_thread_state)
{
#if defined(__ANDROID__)
	printf("    skipping (host-only: -r / with host binaries)\n");
	return;
#else
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/spawn-cleanup-%d", TAWCROOT_TEST_TMPDIR,
		 (int)getpid());
	rh_rmrf(dir);
	test_true(rh_mkdir_p(dir, 0555));

	VecStr v = vec_str_init();
	const char *cmd[] = { TAWCROOT_PROD_BIN, "-r", "/", "--",
			      TAWCROOT_DYNAMIC_SPAWN_CLEANUP_BIN, dir };
	for (size_t i = 0; i < sizeof cmd / sizeof cmd[0]; i++)
		vec_str_push(&v, cmd[i]);
	int rc = -1;
	FailableResult res = run_subproc((SubprocArgs){
		.vec_cmd = v, .exit_code = &rc,
	});
	failable_result_drop(&res);
	test_int_eq(rc, 42);

	struct stat st;
	test_int_eq(stat(dir, &st), 0);
	test_int_eq((long)(st.st_mode & 07777), 0555);
	rh_rmrf(dir);
#endif
}
