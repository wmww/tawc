/* Fd handlers: reserved-fd protection (fdtab.h) — a guest argument
 * naming a reserved fd gets EBADF or a fake success — plus the
 * /proc/<pid>/fd and d_type filtering of getdents. Not a security
 * boundary: it guards against close-everything libraries and tools. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "dirent_filter.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "rescue.h"
#include "resume.h"
#include "shm.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

int    tawcroot_reserved_fds[TAWCROOT_MAX_RESERVED_FDS];
size_t tawcroot_n_reserved_fds;

/* The SIGSYS handler reads this table lock-free from sibling threads,
 * and reserves happen from handler context too (shm_open, chroot swap,
 * lazy linkstore fds, socket parents), so two guest threads can be in
 * here at once. Claim a slot with a compare-exchange from "not live" to
 * `fd`, then raise the reader-visible high-water mark; both stores are
 * releases, and tawcroot_fd_is_reserved's acquire load of the count
 * pairs with them. The window where the fd exists but is not yet
 * published is inherent (the fd is born in the kernel before any store)
 * — a sibling thread's close_fds-style sweep in exactly that instant
 * can still close it; bounded, unfixable without stopping the world. */
long tawcroot_fd_record_reserved(int fd)
{
	if (fd < TAWCROOT_RESERVED_FD_BASE) return TAWC_EINVAL;
	for (size_t i = 0; i < TAWCROOT_MAX_RESERVED_FDS; i++) {
		int slot = __atomic_load_n(&tawcroot_reserved_fds[i],
					   __ATOMIC_RELAXED);
		if (slot >= TAWCROOT_RESERVED_FD_BASE) continue;  /* live */
		if (!__atomic_compare_exchange_n(&tawcroot_reserved_fds[i],
						 &slot, fd, 0,
						 __ATOMIC_RELEASE,
						 __ATOMIC_RELAXED))
			continue;  /* lost this slot to another thread */
		size_t n = __atomic_load_n(&tawcroot_n_reserved_fds,
					   __ATOMIC_RELAXED);
		while (n < i + 1 &&
		       !__atomic_compare_exchange_n(&tawcroot_n_reserved_fds,
						    &n, i + 1, 0,
						    __ATOMIC_RELEASE,
						    __ATOMIC_RELAXED))
			;
		return 0;
	}
	return TAWC_ENOSPC;
}

void tawcroot_fd_forget_reserved(int fd)
{
	if (fd < TAWCROOT_RESERVED_FD_BASE) return;
	size_t n = __atomic_load_n(&tawcroot_n_reserved_fds, __ATOMIC_ACQUIRE);
	for (size_t i = 0; i < n; i++) {
		int slot = __atomic_load_n(&tawcroot_reserved_fds[i],
					   __ATOMIC_RELAXED);
		if (slot != fd) continue;
		/* Leave the high-water mark alone: the slot stays inside the
		 * readers' scan range, holding a value no fd can equal. */
		__atomic_store_n(&tawcroot_reserved_fds[i],
				 TAWCROOT_RESERVED_FD_NONE, __ATOMIC_RELEASE);
		return;
	}
}

long tawcroot_fd_reserve(int fd)
{
	if (fd < 0) return TAWC_EBADF;
	long r = tawc_fcntl(fd, F_DUPFD_CLOEXEC, TAWCROOT_RESERVED_FD_BASE);
	if (r < 0) return r;
	/* Table full: an unrecorded high fd would be invisible to
	 * tawcroot_fd_is_reserved — i.e. not actually protected from the
	 * guest. Fail closed rather than hand back a pseudo-reserved fd,
	 * dropping the dup and leaving the caller's original open. */
	long rec = tawcroot_fd_record_reserved((int)r);
	if (rec < 0) {
		tawc_close((int)r);
		return rec;
	}
	tawc_close(fd);
	return r;
}

static long handle_close(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	/* A reserved fd fakes success. The BPF trap covers every fd above
	 * the base, guest-owned ones too: those really close. */
	if (!tawcroot_fd_is_reserved(fd))
		return TAWC_RAW(TAWC_SYS_close, fd, 0, 0, 0, 0, 0);
	return 0;
}

/* <linux/close_range.h> is missing from older uapi headers. */
#define TAWC_CLOSE_RANGE_UNSHARE 0x02U
#define TAWC_CLOSE_RANGE_CLOEXEC 0x04U
#define TAWC_CLONE_FILES         0x0400U
#define TAWC_RLIMIT_NOFILE       7

/* One getdents64 batch for the close_range walk. /proc/<pid>/fd names
 * are bare decimals, so a record is at most 19 + 11 bytes rounded up
 * to 32 — this holds 16 fds per batch and keeps the frame well inside
 * the 1 KiB handler cap (stack_budget.h). */
#define CLOSE_RANGE_DENTS_BUF 512

/* Apply the guest's requested action to one fd. Per-fd errors are
 * ignored, exactly as the kernel's close_range does. */
static void close_range_act(unsigned int fd, unsigned int flags)
{
	if (flags & TAWC_CLOSE_RANGE_CLOEXEC)
		(void)TAWC_RAW(TAWC_SYS_fcntl, (long)fd, F_SETFD,
			       FD_CLOEXEC, 0, 0, 0);
	else
		(void)TAWC_RAW(TAWC_SYS_close, (long)fd, 0, 0, 0, 0, 0);
}

/* Last-resort walk when /proc/self/fd can't be opened (EMFILE/ENFILE,
 * no /proc mounted): try every number up to the soft RLIMIT_NOFILE.
 * Slow, but bounded and correct, and only reachable when the process
 * is already out of descriptors. */
static long close_range_linear(unsigned int first, unsigned int last,
			       unsigned int flags)
{
	struct { unsigned long long cur, max; } rl = { 0, 0 };
	unsigned int hi = last;
	if (TAWC_RAW(TAWC_SYS_prlimit64, 0, TAWC_RLIMIT_NOFILE,
		     0, (long)&rl, 0, 0) == 0 &&
	    rl.cur > 0 && rl.cur - 1 < (unsigned long long)hi)
		hi = (unsigned int)(rl.cur - 1);
	if (first > hi) return 0;
	for (unsigned int fd = first;; fd++) {
		if (!tawcroot_fd_is_reserved((int)fd))
			close_range_act(fd, flags);
		if (fd == hi) break;
	}
	return 0;
}

/* One pass over an already-rewound /proc/self/fd. Returns the number of
 * fds acted on, or -errno if getdents64 itself failed. */
static long close_range_pass(int dirfd, unsigned int first,
			     unsigned int last, unsigned int flags)
{
	char buf[CLOSE_RANGE_DENTS_BUF];
	long acted = 0;
	for (;;) {
		long n = TAWC_RAW(TAWC_SYS_getdents64, dirfd, (long)buf,
				  (long)sizeof buf, 0, 0, 0);
		if (n < 0) return n;
		if (n == 0) return acted;
		for (long i = 0; i + 19 <= n;) {
			unsigned short reclen;
			__builtin_memcpy(&reclen, buf + i + 16, 2);
			if (reclen < 20 || i + (long)reclen > n) break;
			const char *name = buf + i + 19;
			/* The kernel NUL-terminates inside the record; bail
			 * on the buffer rather than trust it blindly. */
			long k = i + 19;
			while (k < i + reclen && buf[k]) k++;
			if (k == i + reclen) break;
			i += reclen;

			int fd;
			if (!tawcroot_dirent_filter_dname_to_fd(name, &fd))
				continue;  /* "." / ".." */
			if ((unsigned int)fd < first ||
			    (unsigned int)fd > last) continue;
			if (fd == dirfd) continue;  /* ours, closed below */
			if (tawcroot_fd_is_reserved(fd)) continue;
			close_range_act((unsigned int)fd, flags);
			acted++;
		}
	}
}

/* close_range is emulated, never re-issued: bionic gained it at API 34,
 * so older app policies trap NR 436 and a nested SIGSYS kills us
 * (sigsys-handler.md "Never emit a syscall newer than the oldest
 * Android policy"). Walk /proc/self/fd instead, skipping reserved fds
 * exactly — our non-CLOEXEC shm fds must not be swept into CLOEXEC. */
static long handle_close_range(const tawcroot_syscall_args *args,
			       ucontext_t *uc)
{
	(void)uc;
	unsigned int first = (unsigned int)args->a;
	unsigned int last  = (unsigned int)args->b;
	unsigned int flags = (unsigned int)args->c;

	if (first > last) return TAWC_EINVAL;
	if (flags & ~(TAWC_CLOSE_RANGE_UNSHARE | TAWC_CLOSE_RANGE_CLOEXEC))
		return TAWC_EINVAL;

	/* unshare is allowed by every Android app policy. */
	if (flags & TAWC_CLOSE_RANGE_UNSHARE) {
		long rv = TAWC_RAW(TAWC_SYS_unshare, TAWC_CLONE_FILES,
				   0, 0, 0, 0, 0);
		if (rv < 0) return rv;
	}

	long dirfd = TAWC_RAW(TAWC_SYS_openat, AT_FDCWD,
			      (long)"/proc/self/fd",
			      O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	if (dirfd < 0) return close_range_linear(first, last, flags);

	/* Closing mutates the directory we're iterating, so repeat until
	 * a pass finds nothing left to close (glibc __closefrom_fallback's
	 * shape). CLOEXEC mode doesn't remove entries, so one pass does. */
	for (;;) {
		long acted = close_range_pass((int)dirfd, first, last, flags);
		if (acted < 0) {
			tawc_close((int)dirfd);
			return close_range_linear(first, last, flags);
		}
		if (acted == 0 || (flags & TAWC_CLOSE_RANGE_CLOEXEC)) break;
		if (tawc_lseek((int)dirfd, 0, SEEK_SET) < 0) break;
	}
	tawc_close((int)dirfd);
	return 0;
}

static long handle_dup(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int oldfd = (int)args->a;
	if (tawcroot_fd_is_reserved(oldfd)) return TAWC_EBADF;
	return TAWC_RAW(TAWC_SYS_dup, oldfd, 0, 0, 0, 0, 0);
}

#if defined(__x86_64__)
/* Android's policy traps dup2; issue dup3. dup2(fd, fd) is a no-op
 * returning fd (or EBADF) where dup3 would EINVAL. */
static long handle_dup2(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int oldfd = (int)args->a;
	int newfd = (int)args->b;
	if (tawcroot_fd_is_reserved(oldfd) ||
	    tawcroot_fd_is_reserved(newfd)) return TAWC_EBADF;
	if (oldfd == newfd) {
		long r = tawc_fcntl(oldfd, F_GETFD, 0);
		return r < 0 ? r : (long)newfd;
	}
	return TAWC_RAW(TAWC_SYS_dup3, oldfd, newfd, 0, 0, 0, 0);
}
#endif

static long handle_dup3(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int oldfd = (int)args->a;
	int newfd = (int)args->b;
	int flags = (int)args->c;
	/* Only fds we hold are off limits; any other newfd, above the
	 * base too, is the guest's (fdtab.h). */
	if (tawcroot_fd_is_reserved(oldfd) ||
	    tawcroot_fd_is_reserved(newfd)) return TAWC_EBADF;
	return TAWC_RAW(TAWC_SYS_dup3, oldfd, newfd, flags, 0, 0, 0);
}

/* fchdir(reserved) would put the cwd on a rootfs/bind fd: EBADF. */
static long handle_fchdir(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	if (tawcroot_fd_is_reserved(fd)) return TAWC_EBADF;
	/* An unsearchable directory is the DAC rescue's to open. */
	tawcroot_rescue_note(fd, "");
	return TAWC_RAW(TAWC_SYS_fchdir, fd, 0, 0, 0, 0, 0);
}

static long handle_fcntl(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	int fd  = (int)args->a;
	int op  = (int)args->b;
	long a3 = args->c;
	if (tawcroot_fd_is_reserved(fd)) return TAWC_EBADF;

	/* F_DUPFD needs no guard: reserved fds are never free. */
	long sr;
	if (tawcroot_shm_seal_fcntl(fd, op, a3, &sr)) return sr;
	/* A guest fd above the floor traps too: its lock waits run in
	 * guest context (resume.h), like everyone else's. */
	if (op == F_SETLKW || op == 38 /* F_OFD_SETLKW */) {
		const long a[6] = { fd, op, a3, 0, 0, 0 };
		long h = tawcroot_handoff(uc, TAWC_SYS_fcntl, a,
					  TAWC_HANDOFF_POST_NONE, 0, 0);
		if (h != TAWC_EAGAIN) return h;
	}
	return TAWC_RAW(TAWC_SYS_fcntl, fd, op, a3, 0, 0, 0);
}

/* Listings of /proc/<pid>/fd drop reserved fds: close() fakes success
 * for them, so glibc's closefrom fallback (close, rewind, repeat until
 * a pass closes nothing) would spin forever on a listing that keeps
 * showing them (pacman-key at 100% CPU). Other dirs get the d_type
 * rewrite. A batch with no DT_LNK/DT_UNKNOWN record needs neither and
 * costs nothing; else classification is one readlink, plus a store
 * probe (fstatat) while the store is LATENT. */
static long handle_getdents64(const tawcroot_syscall_args *args,
			      ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	void *buf = (void *)(uintptr_t)args->b;
	unsigned int count = (unsigned int)args->c;

	long n = TAWC_RAW(TAWC_SYS_getdents64, fd, (long)buf,
	                  (long)count, 0, 0, 0);
	if (n <= 0 || tawcroot_n_reserved_fds == 0 ||
	    !tawcroot_dirent_filter_may_filter(buf, n))
		return n;

	char self_path[32];
	if (tawc_proc_fd_path(self_path, sizeof self_path, fd, 0) < 0)
		return n;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *proc_link = scratch->buf[0];
	long ln = tawc_readlinkat(AT_FDCWD, self_path,
	                          proc_link, TAWCROOT_PATH_SCRATCH_SIZE);
	if (ln <= 0 || ln >= (long)TAWCROOT_PATH_SCRATCH_SIZE) return n;

	/* /proc/<pid>/fd first: with `-r /` it is also "under the rootfs". */
	if (!tawcroot_dirent_filter_is_proc_fd_link(proc_link, ln)) {
		/* Emulated names must not advertise DT_LNK: type-trusting
		 * walkers would never stat into the fixed-up handlers. Every
		 * DT_LNK in rootfs-view and same-fs bind dirs becomes
		 * DT_UNKNOWN (in-buffer, no extra syscalls). Cross-fs binds
		 * (/system, procfs) cannot hold token names. */
		if (tawcroot_linkstore_latent_upgrade() < 0) return n;
		if (tawcroot_host_path_under_rootfs(proc_link, (size_t)ln))
			return tawcroot_dirent_filter_delink_types(buf, n);
		struct stat dst;
		char *gv = scratch->buf[1];
		if (tawcroot_store_dev &&
		    TAWC_RAW(TAWC_SYS_fstat, fd, (long)&dst, 0, 0, 0, 0) == 0 &&
		    (unsigned long)dst.st_dev == tawcroot_store_dev &&
		    tawcroot_host_path_to_guest_abs(proc_link, (size_t)ln, gv,
		                                    TAWCROOT_PATH_SCRATCH_SIZE) > 0)
			return tawcroot_dirent_filter_delink_types(buf, n);
		return n;
	}

	/* A batch of only reserved fds compacts to 0, which would read as
	 * end-of-directory: pull the next one instead. */
	for (;;) {
		long compacted = tawcroot_dirent_filter_compact(
			buf, n, tawcroot_reserved_fds,
			tawcroot_n_reserved_fds);
		if (compacted > 0) return compacted;
		n = TAWC_RAW(TAWC_SYS_getdents64, fd, (long)buf,
		             (long)count, 0, 0, 0);
		if (n <= 0) return n;  /* true EOF (0) or error */
	}
}

#if defined(__x86_64__)
/* Legacy getdents is allowed by Android but needs the same filtering:
 * run getdents64 and repack in place (same reclen on x86_64). */
static long handle_getdents(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	long n = handle_getdents64(args, uc);
	if (n <= 0) return n;
	return tawcroot_dirent_filter_repack_legacy(
		(void *)(uintptr_t)args->b, n);
}
#endif

void tawcroot_fd_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_close,       handle_close);
	tawcroot_dispatch_install(TAWC_SYS_close_range, handle_close_range);
	tawcroot_dispatch_install(TAWC_SYS_dup,         handle_dup);
	tawcroot_dispatch_install(TAWC_SYS_dup3,        handle_dup3);
	tawcroot_dispatch_install(TAWC_SYS_fchdir,      handle_fchdir);
	tawcroot_dispatch_install(TAWC_SYS_fcntl,       handle_fcntl);
	/* fcntl traps only for what handle_fcntl acts on: reserved fds
	 * (at or above the floor, like close) and the seal commands shm.c
	 * emulates. Everything else, F_SETLKW and F_OFD_SETLKW included,
	 * runs natively, so a lock wait answers signals. */
	tawcroot_dispatch_trap_if(TAWC_SYS_fcntl, TAWC_TRAP_ARG_GE, 0,
				  TAWCROOT_RESERVED_FD_BASE);
	tawcroot_dispatch_trap_if(TAWC_SYS_fcntl, TAWC_TRAP_ARG_EQ, 1,
				  F_ADD_SEALS);
	tawcroot_dispatch_trap_if(TAWC_SYS_fcntl, TAWC_TRAP_ARG_EQ, 1,
				  F_GET_SEALS);
	tawcroot_dispatch_install(TAWC_SYS_getdents64,  handle_getdents64);
	tawcroot_ioctl_register();
#if defined(__x86_64__)
	tawcroot_dispatch_install(TAWC_SYS_dup2,        handle_dup2);
	tawcroot_dispatch_install(TAWC_SYS_getdents,     handle_getdents);
#endif
}
