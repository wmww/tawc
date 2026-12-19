/* chroot(2) emulation: swap the root view. See include/chroot.h and
 * notes/tawcroot/path-translation.md §"chroot emulation". */

#include <stddef.h>
#include <stdint.h>
#include <ucontext.h>

#include <sys/stat.h>

#include "chroot.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "sysnr.h"
#include "tawc_uapi.h"
#include "usercopy.h"
#include "tawc_string.h"

/* Open the chroot target O_PATH (not yet reserved). Chroot is a read
 * and is allowed into an RO bind, like the kernel; *ro_out reports it
 * so the whole new view becomes read-only. */
static long open_chroot_target(const char *guest_path, int *ro_out,
			       int *route_out)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *path_buf = scratch->buf[0];
	long n = tawc_copy_string_from_guest(
		path_buf, TAWCROOT_PATH_SCRATCH_SIZE, guest_path);
	if (n < 0) return n;

	char *suffix = scratch->buf[1];
	tawcroot_path_result r = tawcroot_path_translate(
		path_buf, suffix, TAWCROOT_PATH_SCRATCH_SIZE,
		TAWCROOT_PATH_FOLLOW, TAWCROOT_PATH_INTENT_READ);
	if (r.err) return r.err;
	*ro_out = r.ro;
	*route_out = r.base_fd;
	/* "" (the base dir itself) needs AT_EMPTY_PATH, which O_PATH
	 * openat only honours on newer kernels; "." works everywhere. */
	return tawc_openat(r.base_fd, suffix[0] ? suffix : ".",
			   O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
}

/* 1 iff this process has one thread: nothing else can be mid-
 * translation on the old root fd (the SIGSYS handler runs masked).
 * CLONE_VM children without CLONE_THREAD aren't counted; vfork ones
 * are suspended. */
static int single_threaded(void)
{
	long fd = tawc_openat(AT_FDCWD, "/proc/self/status",
			      O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) return 0;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *buf = scratch->buf[0];
	long n = tawc_read((int)fd, buf, TAWCROOT_PATH_SCRATCH_SIZE - 1);
	tawc_close((int)fd);
	if (n <= 0) return 0;
	buf[n] = 0;
	for (const char *p = buf; *p; p++) {
		if ((p == buf || p[-1] == '\n') &&
		    tawc_starts_with(p, "Threads:")) {
			p += 8;
			while (*p == ' ' || *p == '\t') p++;
			return p[0] == '1' && (p[1] == '\n' || p[1] == 0);
		}
	}
	return 0;
}

static int same_inode(int a, int b)
{
	struct stat sa, sb;
	return TAWC_RAW(TAWC_SYS_fstat, a, (long)&sa, 0, 0, 0, 0) == 0 &&
	       TAWC_RAW(TAWC_SYS_fstat, b, (long)&sb, 0, 0, 0, 0) == 0 &&
	       sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

static long handle_chroot(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	const char *gpath = (const char *)(uintptr_t)args->a;
	if (!gpath) return TAWC_EFAULT;

	int ro = 0, route = -1;
	long fd = open_chroot_target(gpath, &ro, &route);
	if (fd < 0) return fd;
	/* chroot("/"), chroot("."): the view is unchanged. */
	if (route == tawcroot_view_rootfs_fd() && same_inode((int)fd, route)) {
		tawc_close((int)fd);
		return 0;
	}

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *host = scratch->buf[0];
	long hn = tawcroot_proc_fd_to_host_path(
		(int)fd, host, TAWCROOT_PATH_SCRATCH_SIZE);
	if (hn < 0) {
		tawc_close((int)fd);
		return hn;
	}
	/* The new root's guest path in the OLD view, by the bind (or
	 * rootfs) the target routed through: binds are mount points, so
	 * they re-anchor in guest coordinates. Unnameable (out of view)
	 * drops every bind. */
	char *guest = scratch->buf[1];
	long gn = tawcroot_host_path_to_guest_abs_via(
		route, host, (size_t)hn, guest, TAWCROOT_PATH_SCRATCH_SIZE);

	long resv = tawcroot_fd_reserve((int)fd);
	if (resv < 0) {
		tawc_close((int)fd);
		return resv;
	}

	tawcroot_view_write_begin();
	int old_root = tawcroot_rootfs_fd;
	tawcroot_path_binds_reanchor(tawcroot_binds, tawcroot_n_binds,
				     gn < 0 ? NULL : guest);
	tawcroot_guest_exe_reanchor(gn < 0 ? NULL : guest);
	for (size_t i = 0; i < (size_t)hn; i++)
		tawcroot_rootfs_host_path[i] = host[i];
	tawcroot_rootfs_host_path[hn] = 0;
	tawcroot_rootfs_host_path_len = (size_t)hn;
	tawcroot_rootfs_fd = (int)resv;
	tawcroot_root_ro = ro;
	tawcroot_path_memoize_well_known();
	tawcroot_view_write_end();

	/* The old root's slot: another thread may still be using a
	 * translation made on it, so it is only given back when there is
	 * no other thread; otherwise it stays reserved (status.md). */
	if (single_threaded()) {
		tawcroot_fd_forget_reserved(old_root);
		tawc_close(old_root);
	}
	return 0;
}

void tawcroot_chroot_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_chroot, handle_chroot);
}
