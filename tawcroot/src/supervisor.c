/* Per-process supervisor bootstrap. See include/supervisor.h. */

#include <stddef.h>
#include <stdint.h>

#include "dispatch.h"
#include "fdtab.h"
#include "handler.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "raw_sys.h"
#include "shm.h"
#include "supervisor.h"
#include "tawc_uapi.h"
#include "usercopy.h"
#include "stack_budget.h"

/* Init-only: runs on tawcroot's own full-size stack, never on a
 * guest thread's stack. */
TAWCROOT_FRAME_CAP_EXEMPT

void tawcroot_supervisor_init(const struct tawcroot_supervisor_args *args)
{
	/* (1) Open the rootfs O_PATH. Reserve into the high-fd range so
	 * the guest can't address it with low-numbered relative dirfds. */
	long rfd = tawc_openat(AT_FDCWD, args->rootfs_host_path,
	                       O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
	if (rfd < 0) {
		tawc_io_str("tawcroot: open rootfs failed: ");
		tawc_io_str(args->rootfs_host_path);
		tawc_io_str("\n");
		tawc_exit_group(90);
	}
	long resv = tawcroot_fd_reserve((int)rfd);
	if (resv < 0) tawc_exit_group(91);
	tawcroot_rootfs_fd = (int)resv;

	/* (2) The canonical host path (what getcwd and readlink report),
	 * via /proc/self/fd: on Android /data/user/0/<pkg> is
	 * /data/data/<pkg> to the kernel, and a mismatch breaks getcwd's
	 * reverse translation. Falls back to the given path without /proc.
	 * Trailing slashes stripped for path.c's prefix match. */
	{
		char canon[sizeof tawcroot_rootfs_host_path];
		long rl = tawcroot_proc_fd_to_host_path(tawcroot_rootfs_fd,
		                                        canon, sizeof canon);
		long kn = tawc_str_copy(tawcroot_rootfs_host_path,
		                        sizeof tawcroot_rootfs_host_path,
		                        rl > 0 ? canon : args->rootfs_host_path);
		size_t k = kn > 0 ? (size_t)kn : 0;
		while (k > 1 && tawcroot_rootfs_host_path[k - 1] == '/') k--;
		tawcroot_rootfs_host_path[k] = 0;
		tawcroot_rootfs_host_path_len = k;
	}

	/* (3) usercopy probe (process_vm_readv via the stub). */
	long up = tawc_usercopy_init();
	if (up < 0) {
		tawc_io_str("tawcroot: usercopy probe failed\n");
		tawc_exit_group(92);
	}

	/* (4) Bind table. */
	for (size_t i = 0; i < args->n_binds; i++) {
		long br = tawcroot_path_add_bind(args->bind_src[i],
		                                 args->bind_dst[i],
		                                 args->bind_ro[i]);
		if (br < 0) {
			tawc_io_str("tawcroot: bind add failed for ");
			tawc_io_str(args->bind_src[i]);
			tawc_io_str(" -> ");
			tawc_io_str(args->bind_dst[i]);
			tawc_io_str("\n");
			tawc_exit_group(93);
		}
	}

	/* (5) Inherited /dev/shm table: the memfds survived the execveat
	 * under the same numbers; rebuild the name map and reserve them. */
	if (args->n_shm > 0) {
		tawcroot_shm_reset();
		for (size_t i = 0; i < args->n_shm; i++) {
			long sr = tawcroot_shm_register(args->shm_names[i],
			                                args->shm_fds[i]);
			if (sr < 0) tawc_exit_group(95);
		}
	}

	/* (5.5) Hardlink-emulation store (linkstore.h); never fails hard. */
	tawcroot_linkstore_configure(args->store_host_path);

	/* (6) Memoise well-known guest paths and initialise the dispatch
	 * table BEFORE installing the handler. The handler reads both. */
	tawcroot_path_memoize_well_known();
	tawcroot_dispatch_init();

	/* (7) Install the SIGSYS handler. After this point we can run
	 * code that may itself trap under Android's stacked filter. */
	long inst = tawcroot_install_handler();
	if (inst != 0) tawc_exit_group(94);

	/* (8) Replace the inherited signal mask. A blocked SIGSYS makes
	 * the kernel kill on the next trap. The top-level entry starts
	 * empty: the JVM that spawns us routinely blocks SIGCHLD/SIGPIPE/
	 * SIGUSR1/SIGSYS, and daemons started later would hang on them.
	 * --exec-child restores the guest's mask (execve keeps it); its
	 * inherited mask is the handler's block-all. */
	{
		uint64_t mask = args->sigmask;
		(void)TAWC_RAW(TAWC_SYS_rt_sigprocmask, 2 /*SIG_SETMASK*/,
		               (long)&mask, 0, 8, 0, 0);
	}

	/* (9) Stash /proc/self/exe (libtawcroot's host path) so the
	 * readlink handler can recognise it bouncing back through
	 * `readlinkat(O_PATH-fd, "")` (the bypass glibc's realpath uses
	 * for /proc/self/exe). Pinned for the life of the APK install,
	 * so the value stays valid across subsequent execveats. */
	tawcroot_init_self_host_path();
}
