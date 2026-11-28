/* x86_64 non-*at path syscalls (aarch64 has none): each is re-dispatched
 * to its *at handler. Android's app filter refuses the legacy NRs, and
 * static or non-glibc binaries still issue them. */

#include <stddef.h>
#include <stdint.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "syscalls_fs.h"
#include "syscalls_fs_internal.h"
#include "sysnr.h"
#include "tawc_uapi.h"
#include "usercopy.h"

#if defined(__x86_64__)

/* Call the handler installed for `at_nr` with a rebuilt frame. `nr`
 * stays the legacy one (handle_faccessat's faccessat2 check,
 * handle_chown_legacy). */
static long via_at(int at_nr, const tawcroot_syscall_args *args,
		   ucontext_t *uc, long a, long b, long c, long d, long e)
{
	tawcroot_syscall_args s = *args;
	s.a = a; s.b = b; s.c = c; s.d = d; s.e = e;
	return tawcroot_dispatch_get(at_nr)(&s, uc);
}

static long handle_stat(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_fstatat, args, uc,
		AT_FDCWD, args->a, args->b, 0, 0); }

static long handle_lstat(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_fstatat, args, uc,
		AT_FDCWD, args->a, args->b, AT_SYMLINK_NOFOLLOW, 0); }

static long handle_access(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_faccessat, args, uc,
		AT_FDCWD, args->a, args->b, 0, 0); }

static long handle_readlink(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_readlinkat, args, uc,
		AT_FDCWD, args->a, args->b, args->c, 0); }

static long handle_chmod(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_fchmodat, args, uc,
		AT_FDCWD, args->a, args->b, 0, 0); }

static long handle_mkdir(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_mkdirat, args, uc,
		AT_FDCWD, args->a, args->b, 0, 0); }

static long handle_unlink(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_unlinkat, args, uc, AT_FDCWD, args->a, 0, 0, 0); }

static long handle_rmdir(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_unlinkat, args, uc,
		AT_FDCWD, args->a, AT_REMOVEDIR, 0, 0); }

/* chown and lchown (NOFOLLOW). */
static long handle_chown_legacy(const tawcroot_syscall_args *args,
				ucontext_t *uc)
{
	int flags = args->nr == TAWC_SYS_lchown ? AT_SYMLINK_NOFOLLOW : 0;
	return via_at(TAWC_SYS_fchownat, args, uc,
		      AT_FDCWD, args->a, args->b, args->c, flags);
}

static long handle_link_legacy(const tawcroot_syscall_args *args,
			       ucontext_t *uc)
{ return via_at(TAWC_SYS_linkat, args, uc,
		AT_FDCWD, args->a, AT_FDCWD, args->b, 0); }

static long handle_symlink_legacy(const tawcroot_syscall_args *args,
				  ucontext_t *uc)
{ return via_at(TAWC_SYS_symlinkat, args, uc,
		args->a, AT_FDCWD, args->b, 0, 0); }

static long handle_rename_legacy(const tawcroot_syscall_args *args,
				 ucontext_t *uc)
{ return via_at(TAWC_SYS_renameat2, args, uc,
		AT_FDCWD, args->a, AT_FDCWD, args->b, 0); }

static long handle_open_legacy(const tawcroot_syscall_args *args,
			       ucontext_t *uc)
{ return via_at(TAWC_SYS_openat, args, uc,
		AT_FDCWD, args->a, args->b, args->c, 0); }

/* creat ≡ open(O_WRONLY | O_CREAT | O_TRUNC). */
static long handle_creat(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_openat, args, uc,
		AT_FDCWD, args->a, O_WRONLY | O_CREAT | O_TRUNC, args->b, 0); }

/* The time trio goes through handle_utimensat with a timespec[2] on our
 * stack (same address space). None of them has a NOFOLLOW form. */
static long utimes_via_at(const tawcroot_syscall_args *args, ucontext_t *uc,
			  long dirfd, long path, const long *ts)
{
	return via_at(TAWC_SYS_utimensat, args, uc, dirfd, path, (long)ts,
		      0, 0);
}

/* utime(path, struct utimbuf *): two whole-second times. */
static long handle_utime(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	if (!args->b) return utimes_via_at(args, uc, AT_FDCWD, args->a, 0);
	long sec[2];
	long e = tawc_copy_from_guest(sec, sizeof sec, (const void *)args->b);
	if (e < 0) return e;
	long ts[4] = { sec[0], 0, sec[1], 0 };
	return utimes_via_at(args, uc, AT_FDCWD, args->a, ts);
}

/* utimes / futimesat: timeval[2], with the kernel's usec range check. */
static long timeval_pair_at(const tawcroot_syscall_args *args,
			    ucontext_t *uc, long dirfd, long path, long gtv)
{
	if (!gtv) return utimes_via_at(args, uc, dirfd, path, 0);
	long tv[4];  /* {sec, usec} x2 */
	long e = tawc_copy_from_guest(tv, sizeof tv, (const void *)gtv);
	if (e < 0) return e;
	if (tv[1] < 0 || tv[1] >= 1000000 || tv[3] < 0 || tv[3] >= 1000000)
		return TAWC_EINVAL;
	long ts[4] = { tv[0], tv[1] * 1000, tv[2], tv[3] * 1000 };
	return utimes_via_at(args, uc, dirfd, path, ts);
}

static long handle_utimes(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return timeval_pair_at(args, uc, AT_FDCWD, args->a, args->b); }

static long handle_futimesat(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return timeval_pair_at(args, uc, args->a, args->b, args->c); }

static long handle_mknod(const tawcroot_syscall_args *args, ucontext_t *uc)
{ return via_at(TAWC_SYS_mknodat, args, uc,
		AT_FDCWD, args->a, args->b, args->c, 0); }

void tawcroot_fs_legacy_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_open,        handle_open_legacy);
	tawcroot_dispatch_install(TAWC_SYS_creat,       handle_creat);
	tawcroot_dispatch_install(TAWC_SYS_utime,       handle_utime);
	tawcroot_dispatch_install(TAWC_SYS_utimes,      handle_utimes);
	tawcroot_dispatch_install(TAWC_SYS_futimesat,   handle_futimesat);
	tawcroot_dispatch_install(TAWC_SYS_stat,        handle_stat);
	tawcroot_dispatch_install(TAWC_SYS_lstat,       handle_lstat);
	tawcroot_dispatch_install(TAWC_SYS_access,      handle_access);
	tawcroot_dispatch_install(TAWC_SYS_readlink,    handle_readlink);
	tawcroot_dispatch_install(TAWC_SYS_chmod,       handle_chmod);
	tawcroot_dispatch_install(TAWC_SYS_chown,       handle_chown_legacy);
	tawcroot_dispatch_install(TAWC_SYS_lchown,      handle_chown_legacy);
	tawcroot_dispatch_install(TAWC_SYS_mkdir,       handle_mkdir);
	tawcroot_dispatch_install(TAWC_SYS_rmdir,       handle_rmdir);
	tawcroot_dispatch_install(TAWC_SYS_unlink,      handle_unlink);
	tawcroot_dispatch_install(TAWC_SYS_link,        handle_link_legacy);
	tawcroot_dispatch_install(TAWC_SYS_symlink,     handle_symlink_legacy);
	tawcroot_dispatch_install(TAWC_SYS_rename,      handle_rename_legacy);
	tawcroot_dispatch_install(TAWC_SYS_mknod,       handle_mknod);
}

#endif  /* __x86_64__ */
