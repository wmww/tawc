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

/* Path xattr calls have no *at form (tawcroot_fs_proc_path). An
 * emulated NOFOLLOW leaf targets the object; a dangling one keeps
 * acting on the name. */
static int xattr_nofollow(long nr)
{
	return nr == TAWC_SYS_lsetxattr || nr == TAWC_SYS_lgetxattr ||
	       nr == TAWC_SYS_llistxattr || nr == TAWC_SYS_lremovexattr;
}

static int xattr_writes(long nr)
{
	return nr == TAWC_SYS_setxattr || nr == TAWC_SYS_lsetxattr ||
	       nr == TAWC_SYS_removexattr || nr == TAWC_SYS_lremovexattr;
}

static long xattr_at(const tawcroot_syscall_args *args,
		     struct tawcroot_path_scratch *scratch, int fd,
		     const char *suffix)
{
	long e = tawcroot_fs_proc_path(scratch, fd, suffix);
	if (e) return e;
	return TAWC_RAW(args->nr, (long)scratch->buf[2], args->b, args->c,
			args->d, args->e, 0);
}

static long handle_path_xattr(const tawcroot_syscall_args *args,
			      ucontext_t *uc)
{
	(void)uc;
	int nofollow = xattr_nofollow(args->nr);
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(
		scratch, 0, AT_FDCWD, (const char *)(uintptr_t)args->a,
		nofollow ? TAWCROOT_PATH_NOFOLLOW : TAWCROOT_PATH_FOLLOW,
		xattr_writes(args->nr) ? TAWCROOT_PATH_INTENT_WRITE
				       : TAWCROOT_PATH_INTENT_READ, &t);
	if (e) return e;
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if (nofollow && tawcroot_fs_emulated_leaf(&t, tok)) {
		long rv = xattr_at(args, scratch, tawcroot_store_link_fd, tok);
		if (rv != TAWC_ENOENT) return rv;
	}
	return xattr_at(args, scratch, t.fd, tawcroot_fs_arg(&t));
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
	static const int nrs[] = {
		TAWC_SYS_setxattr,    TAWC_SYS_lsetxattr,
		TAWC_SYS_getxattr,    TAWC_SYS_lgetxattr,
		TAWC_SYS_listxattr,   TAWC_SYS_llistxattr,
		TAWC_SYS_removexattr, TAWC_SYS_lremovexattr,
	};
	for (size_t i = 0; i < sizeof nrs / sizeof *nrs; i++)
		tawcroot_dispatch_install(nrs[i], handle_path_xattr);
	tawcroot_dispatch_install(TAWC_SYS_fsetxattr,   handle_fsetxattr);
	tawcroot_dispatch_install(TAWC_SYS_fremovexattr,handle_fremovexattr);
}
