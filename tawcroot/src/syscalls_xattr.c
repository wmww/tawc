/* xattr handlers: path-bearing *xattr / l*xattr, plus the fd-based
 * writers trapped for the read-only-bind check. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "syscalls_fs.h"
#include "syscalls_fs_internal.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

/* Path xattr calls have no *at form: route through
 * /proc/self/fd/<fd>/<suffix>. "/." for a root keeps l*xattr on the
 * directory, not on the magic link; an emulated NOFOLLOW leaf targets
 * the object (a dangling one keeps acting on the name). */
static const struct {
	int nr, nofollow, write;
} path_xattrs[] = {
	{ TAWC_SYS_setxattr,     0, 1 }, { TAWC_SYS_lsetxattr,    1, 1 },
	{ TAWC_SYS_getxattr,     0, 0 }, { TAWC_SYS_lgetxattr,    1, 0 },
	{ TAWC_SYS_listxattr,    0, 0 }, { TAWC_SYS_llistxattr,   1, 0 },
	{ TAWC_SYS_removexattr,  0, 1 }, { TAWC_SYS_lremovexattr, 1, 1 },
};

static long xattr_at(const tawcroot_syscall_args *args, char *host,
		     int fd, const char *suffix)
{
	long bp = tawc_proc_fd_path(host, TAWCROOT_PATH_SCRATCH_SIZE, fd,
				    suffix);
	if (bp < 0) return bp;
	return TAWC_RAW(args->nr, (long)host, args->b, args->c, args->d,
			args->e, 0);
}

static long handle_path_xattr(const tawcroot_syscall_args *args,
			      ucontext_t *uc)
{
	(void)uc;
	size_t i = 0;
	while (path_xattrs[i].nr != args->nr) i++;
	int nofollow = path_xattrs[i].nofollow;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(
		scratch, 0, AT_FDCWD, (const char *)(uintptr_t)args->a,
		nofollow ? TAWCROOT_PATH_NOFOLLOW : TAWCROOT_PATH_FOLLOW,
		path_xattrs[i].write ? TAWCROOT_PATH_INTENT_WRITE
				     : TAWCROOT_PATH_INTENT_READ, &t);
	if (e) return e;
	char *host = scratch->buf[2];
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if (nofollow && tawcroot_fs_emulated_leaf(&t, tok)) {
		long rv = xattr_at(args, host, tawcroot_store_link_fd, tok);
		if (rv != TAWC_ENOENT) return rv;
	}
	return xattr_at(args, host, t.fd, t.is_root ? "." : t.path);
}

/* fd xattr writers are trapped only for the RO-bind check: an fd opened
 * read-only through an RO bind still writes metadata on the host-RW
 * mount. fgetxattr/flistxattr stay untrapped. */
static long handle_fsetxattr(const tawcroot_syscall_args *args,
			     ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	if (tawcroot_fd_is_reserved(fd)) return TAWC_EBADF;
	if (tawcroot_fs_fd_in_ro_bind(fd, 1)) return TAWC_EROFS;
	return TAWC_RAW(TAWC_SYS_fsetxattr, args->a, args->b, args->c,
			args->d, args->e, 0);
}

static long handle_fremovexattr(const tawcroot_syscall_args *args,
				ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	if (tawcroot_fd_is_reserved(fd)) return TAWC_EBADF;
	if (tawcroot_fs_fd_in_ro_bind(fd, 1)) return TAWC_EROFS;
	return TAWC_RAW(TAWC_SYS_fremovexattr, args->a, args->b, 0, 0, 0, 0);
}

void tawcroot_fs_xattr_register(void)
{
	for (size_t i = 0; i < sizeof path_xattrs / sizeof *path_xattrs; i++)
		tawcroot_dispatch_install(path_xattrs[i].nr,
					  handle_path_xattr);
	tawcroot_dispatch_install(TAWC_SYS_fsetxattr,   handle_fsetxattr);
	tawcroot_dispatch_install(TAWC_SYS_fremovexattr,handle_fremovexattr);
}
