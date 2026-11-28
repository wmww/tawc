/* x86_64-only legacy syscalls (aarch64 has none). The non-*at path
 * calls are re-dispatched to their *at handlers: Android's app filter
 * refuses the legacy NRs, and static or non-glibc binaries still issue
 * them. dup2 and getdents stay in syscalls_fd.c (reserved fds). */

#include <stddef.h>
#include <stdint.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "raw_sys.h"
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

/* x86_64 legacy NRs Android's policy traps (status.md audit): reissue
 * the modern sibling it allows, never the legacy NR (a nested SIGSYS
 * kills). Untrapped they'd be ENOSYS. */

/* poll → ppoll: negative timeout is NULL (infinite). The remaining-time
 * write-back to our stack copy is dropped. */
static long handle_poll(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	long fds_p   = args->a;
	long nfds    = args->b;
	int  tmo_ms  = (int)args->c;
	if (tmo_ms < 0) {
		return TAWC_RAW(TAWC_SYS_ppoll, fds_p, nfds, 0, 0, 8, 0);
	}
	struct { long tv_sec; long tv_nsec; } ts = {
		(long)tmo_ms / 1000,
		(long)(tmo_ms % 1000) * 1000000L,
	};
	return TAWC_RAW(TAWC_SYS_ppoll, fds_p, nfds, (long)&ts, 0, 8, 0);
}

/* epoll_wait → epoll_pwait (mio treats ENOSYS as fatal). */
static long handle_epoll_wait(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	return TAWC_RAW(TAWC_SYS_epoll_pwait,
	                args->a, args->b, args->c, args->d, 0, 8);
}

/* select → pselect6. Legacy select's remaining-time write-back is
 * dropped, as for poll. */
static long handle_select(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	if (args->e == 0)
		return TAWC_RAW(TAWC_SYS_pselect6, args->a, args->b,
		                args->c, args->d, 0, 0);
	struct { long tv_sec; long tv_usec; } tv;
	long cr = tawc_copy_from_guest(&tv, sizeof tv, (const void *)args->e);
	if (cr < 0) return cr;
	/* select normalizes an overflowing tv_usec; pselect6 would EINVAL. */
	if (tv.tv_sec < 0 || tv.tv_usec < 0) return TAWC_EINVAL;
	struct { long tv_sec; long tv_nsec; } ts = {
		tv.tv_sec + tv.tv_usec / 1000000L,
		(tv.tv_usec % 1000000L) * 1000L,
	};
	return TAWC_RAW(TAWC_SYS_pselect6, args->a, args->b, args->c,
	                args->d, (long)&ts, 0);
}

static long handle_pipe(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	return TAWC_RAW(TAWC_SYS_pipe2, args->a, 0, 0, 0, 0, 0);
}

static long handle_eventfd(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	return TAWC_RAW(TAWC_SYS_eventfd2, args->a, 0, 0, 0, 0, 0);
}

static long handle_signalfd(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	return TAWC_RAW(TAWC_SYS_signalfd4, args->a, args->b, args->c,
	                0, 0, 0);
}

static long handle_epoll_create(const tawcroot_syscall_args *args,
                                ucontext_t *uc)
{
	(void)uc;
	/* `size` is only a hint, but still validated. */
	if ((int)args->a <= 0) return TAWC_EINVAL;
	return TAWC_RAW(TAWC_SYS_epoll_create1, 0, 0, 0, 0, 0, 0);
}

static long handle_inotify_init(const tawcroot_syscall_args *args,
                                ucontext_t *uc)
{
	(void)args;
	(void)uc;
	return TAWC_RAW(TAWC_SYS_inotify_init1, 0, 0, 0, 0, 0, 0);
}
void tawcroot_legacy_x86_register(void)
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
	tawcroot_dispatch_install(TAWC_SYS_poll,        handle_poll);
	tawcroot_dispatch_install(TAWC_SYS_epoll_wait,  handle_epoll_wait);
	tawcroot_dispatch_install(TAWC_SYS_select,      handle_select);
	tawcroot_dispatch_install(TAWC_SYS_pipe,        handle_pipe);
	tawcroot_dispatch_install(TAWC_SYS_eventfd,     handle_eventfd);
	tawcroot_dispatch_install(TAWC_SYS_signalfd,    handle_signalfd);
	tawcroot_dispatch_install(TAWC_SYS_epoll_create, handle_epoll_create);
	tawcroot_dispatch_install(TAWC_SYS_inotify_init, handle_inotify_init);
}

#endif  /* __x86_64__ */
