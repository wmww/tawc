/* Per-process supervisor bootstrap. See include/supervisor.h. */

#include <stddef.h>
#include <stdint.h>

#include "dispatch.h"
#include "fdtab.h"
#include "filter.h"
#include "handler.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "raw_sys.h"
#include "shm.h"
#include "supervisor.h"
#include "tawc_string.h"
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

/* Parse "src:dst[:ro]" into a NUL-terminated `src_buf`, a NUL-
 * terminated `dst_buf`, and the read-only flag. A third colon-field
 * must be exactly "ro" (else the malformed-spec -EINVAL → exit 84).
 * Unambiguous by construction on the app path: ExternalBind rejects
 * ':' in bind paths because they travel as `-b src:dst`. Returns
 * 0 / -EINVAL. */
long tawcroot_parse_bind_spec(const char *spec, char *src_buf, size_t src_cap,
                              char *dst_buf, size_t dst_cap, int *ro_out)
{
	size_t i = 0;
	while (spec[i] && spec[i] != ':' && i + 1 < src_cap) {
		src_buf[i] = spec[i];
		i++;
	}
	if (spec[i] != ':') return -22;
	src_buf[i] = 0;

	const char *dst = spec + i + 1;
	size_t j = 0;
	while (dst[j] && dst[j] != ':' && j + 1 < dst_cap) {
		dst_buf[j] = dst[j];
		j++;
	}
	if (j == 0) return -22;
	dst_buf[j] = 0;

	*ro_out = 0;
	if (dst[j] == ':') {
		if (!tawc_streq(dst + j + 1, "ro")) return -22;
		*ro_out = 1;
	} else if (dst[j] != 0) {
		return -22;  /* dst overran dst_cap */
	}
	return 0;
}

void tawcroot_rootfs_init(const char *rootfs,
                          const char *const *bind_specs, size_t n_binds)
{
	if (!rootfs || rootfs[0] != '/') {
		tawc_io_str("tawcroot: -r ROOTFS must be an absolute path\n");
		tawc_exit_group(80);
	}

	/* Static: the bind table keeps these pointers. */
	static char          bind_src_buf[TAWCROOT_MAX_BINDS][1024];
	static char          bind_dst_buf[TAWCROOT_MAX_BINDS][1024];
	static const char   *bind_src[TAWCROOT_MAX_BINDS];
	static const char   *bind_dst[TAWCROOT_MAX_BINDS];
	static unsigned char bind_ro[TAWCROOT_MAX_BINDS];
	for (size_t i = 0; i < n_binds; i++) {
		int ro = 0;
		if (tawcroot_parse_bind_spec(bind_specs[i], bind_src_buf[i],
		                             sizeof bind_src_buf[i],
		                             bind_dst_buf[i],
		                             sizeof bind_dst_buf[i], &ro) < 0) {
			tawc_io_str("tawcroot: malformed -b spec: ");
			tawc_io_str(bind_specs[i]);
			tawc_io_str("\n");
			tawc_exit_group(84);
		}
		bind_src[i] = bind_src_buf[i];
		bind_dst[i] = bind_dst_buf[i];
		bind_ro[i]  = (unsigned char)ro;
	}

	/* Hardlink-emulation store: `tawcroot` next to the rootfs
	 * (distros/<id>/{rootfs,tawcroot}). Off for an overlong path;
	 * links then fall back to symlink emulation. */
	static char store_path[4096];
	const char *store = 0;
	{
		long n = tawc_str_copy(store_path, sizeof store_path, rootfs);
		if (n > 0) {
			/* Strip trailing '/', truncate to the parent dir
			 * (keeping its '/'), append the store name. */
			size_t parent = (size_t)n;
			while (parent > 1 && store_path[parent - 1] == '/')
				parent--;
			while (parent > 0 && store_path[parent - 1] != '/')
				parent--;
			store_path[parent] = 0;
			size_t pos = parent;
			if (parent > 0 &&
			    tawc_str_append(store_path, sizeof store_path,
					    &pos, "tawcroot") == 0)
				store = store_path;
		}
	}

	struct tawcroot_supervisor_args sa = {
		.rootfs_host_path = rootfs,
		.bind_src         = bind_src,
		.bind_dst         = bind_dst,
		.bind_ro          = bind_ro,
		.n_binds          = n_binds,
		.store_host_path  = store,
		/* No inherited shm at top-level entry. */
		.shm_names        = 0,
		.shm_fds          = 0,
		.n_shm            = 0,
	};
	tawcroot_supervisor_init(&sa);

	/* Age-gated stray-temp sweep — top-level entry only (--exec-child
	 * runs per guest exec, and guests from OTHER sessions may still
	 * hold live temps; see linkstore.h). */
	tawcroot_linkstore_tmp_sweep();

	/* PR_SET_NO_NEW_PRIVS is sticky: set once, inherited by every
	 * fork+execve descendant including the --exec-child re-exec.
	 * Filter install needs it. */
	long nnp = tawcroot_set_no_new_privs();
	if (nnp != 0) tawc_exit_group(86);

	/* Feed the filter generator from the dispatch table — single
	 * source of truth for the trap set. */
	int trap_nrs[256];
	const size_t trap_cap = sizeof trap_nrs / sizeof trap_nrs[0];
	size_t n_traps = tawcroot_dispatch_trap_list(trap_nrs, trap_cap);
	/* trap_list returns the *true* count even when the buffer was
	 * truncated. Passing that uncapped count to install_filter would
	 * be an OOB read; abort instead so growth past trap_cap is
	 * surfaced loudly rather than silently corrupting the filter. */
	if (n_traps > trap_cap) {
		tawc_io_str("tawcroot: too many trapped syscalls (");
		tawc_io_dec((long)n_traps);
		tawc_io_str("); bump trap_nrs[]\n");
		tawc_exit_group(89);
	}
	long flt = tawcroot_install_filter(trap_nrs, n_traps);
	if (flt != 0) tawc_exit_group(88);
}
