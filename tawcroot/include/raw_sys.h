/* Tiny libc-free wrappers around tawcroot_raw_syscall(). Used everywhere in
 * the handler hot path and in --exec-child bootstrap (where we can't yet call
 * libc because the inherited filter is live but the handler isn't installed).
 *
 * Naming: tawc_<syscall>(...). Returns the raw syscall return — negative
 * values are -errno, NOT errno-set-and-return-(-1). The handler reads them
 * directly without consulting any libc errno TLS slot. */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "sysnr.h"

extern long tawcroot_raw_syscall(long nr, long a, long b, long c,
				 long d, long e, long f);

#define TAWC_RAW(nr, ...) tawcroot_raw_syscall((nr), ##__VA_ARGS__)

/* Same syscall site, issued with SP pointed at a static slot instead of
 * the current stack — for calls the kernel judges by SP (sigaltstack
 * from a handler running on the altstack) and for exit(2) from a
 * handler whose stack is being given back: `release`, if non-NULL, is
 * zeroed after the function's last stack access and before the
 * syscall, so the thread never touches a slot it has freed. Caller
 * must have all signals blocked (the SIGSYS handler does). */
extern long tawcroot_raw_syscall_off_stack(long nr, long a, long b,
					   uint8_t *release);

static inline long tawc_write(int fd, const void *buf, size_t n)
{ return TAWC_RAW(TAWC_SYS_write, fd, (long)buf, (long)n, 0, 0, 0); }

__attribute__((noreturn))
static inline void tawc_exit_group(int status)
{
	(void)TAWC_RAW(TAWC_SYS_exit_group, status, 0, 0, 0, 0, 0);
	__builtin_unreachable();
}

static inline long tawc_getpid(void)
{ return TAWC_RAW(TAWC_SYS_getpid, 0, 0, 0, 0, 0, 0); }

static inline long tawc_getppid(void)
{ return TAWC_RAW(TAWC_SYS_getppid, 0, 0, 0, 0, 0, 0); }

static inline long tawc_setsid(void)
{ return TAWC_RAW(TAWC_SYS_setsid, 0, 0, 0, 0, 0, 0); }

static inline long tawc_getuid(void)
{ return TAWC_RAW(TAWC_SYS_getuid, 0, 0, 0, 0, 0, 0); }

static inline long tawc_getgid(void)
{ return TAWC_RAW(TAWC_SYS_getgid, 0, 0, 0, 0, 0, 0); }

static inline long tawc_prctl(int op, long a, long b, long c, long d)
{ return TAWC_RAW(TAWC_SYS_prctl, op, a, b, c, d, 0); }

static inline long tawc_seccomp(unsigned int op, unsigned int flags,
				const void *args)
{ return TAWC_RAW(TAWC_SYS_seccomp, op, flags, (long)args, 0, 0, 0); }

static inline long tawc_rt_sigaction(int sig, const void *act, void *old,
				     size_t sigsetsize)
{ return TAWC_RAW(TAWC_SYS_rt_sigaction, sig, (long)act, (long)old,
		  (long)sigsetsize, 0, 0); }

static inline long tawc_read(int fd, void *buf, size_t n)
{ return TAWC_RAW(TAWC_SYS_read, fd, (long)buf, (long)n, 0, 0, 0); }

static inline long tawc_close(int fd)
{ return TAWC_RAW(TAWC_SYS_close, fd, 0, 0, 0, 0, 0); }

static inline long tawc_lseek(int fd, long off, int whence)
{ return TAWC_RAW(TAWC_SYS_lseek, fd, off, whence, 0, 0, 0); }

static inline long tawc_fcntl(int fd, int op, long arg)
{ return TAWC_RAW(TAWC_SYS_fcntl, fd, op, arg, 0, 0, 0); }

static inline long tawc_memfd_create(const char *name, unsigned int flags)
{ return TAWC_RAW(TAWC_SYS_memfd_create, (long)name, flags, 0, 0, 0, 0); }

static inline long tawc_execveat(int dirfd, const char *path,
				 char *const argv[], char *const envp[],
				 int flags)
{ return TAWC_RAW(TAWC_SYS_execveat, dirfd, (long)path, (long)argv,
		  (long)envp, flags, 0); }

static inline long tawc_openat(int dirfd, const char *path, int flags, int mode)
{ return TAWC_RAW(TAWC_SYS_openat, dirfd, (long)path, flags, mode, 0, 0); }

static inline long tawc_readlinkat(int dirfd, const char *path,
				   char *buf, size_t n)
{ return TAWC_RAW(TAWC_SYS_readlinkat, dirfd, (long)path, (long)buf,
		  (long)n, 0, 0); }

static inline long tawc_getdents64(int fd, void *buf, size_t n)
{ return TAWC_RAW(TAWC_SYS_getdents64, fd, (long)buf, (long)n, 0, 0, 0); }

/* mmap / mprotect / munmap / pread / getrandom — the ELF loader and
 * elsewhere. */
static inline long tawc_mmap(void *addr, size_t len, int prot, int flags,
                             int fd, long offset)
{ return TAWC_RAW(TAWC_SYS_mmap, (long)addr, (long)len, prot, flags, fd, offset); }

static inline long tawc_mprotect(void *addr, size_t len, int prot)
{ return TAWC_RAW(TAWC_SYS_mprotect, (long)addr, (long)len, prot, 0, 0, 0); }

static inline long tawc_munmap(void *addr, size_t len)
{ return TAWC_RAW(TAWC_SYS_munmap, (long)addr, (long)len, 0, 0, 0, 0); }

static inline long tawc_mremap(void *old, size_t old_len, size_t new_len,
                               int flags)
{ return TAWC_RAW(TAWC_SYS_mremap, (long)old, (long)old_len, (long)new_len,
		  flags, 0, 0); }

static inline long tawc_ftruncate(int fd, long len)
{ return TAWC_RAW(TAWC_SYS_ftruncate, fd, len, 0, 0, 0, 0); }

/* prlimit64(0, res, NULL, out): read the calling process's limit. */
static inline long tawc_getrlimit64(int res, void *out)
{ return TAWC_RAW(TAWC_SYS_prlimit64, 0, res, 0, (long)out, 0, 0); }

static inline long tawc_pread64(int fd, void *buf, size_t n, long off)
{ return TAWC_RAW(TAWC_SYS_pread64, fd, (long)buf, (long)n, off, 0, 0); }
static inline long tawc_pwrite64(int fd, const void *buf, size_t n, long off)
{ return TAWC_RAW(TAWC_SYS_pwrite64, fd, (long)buf, (long)n, off, 0, 0); }

static inline long tawc_getrandom(void *buf, size_t n, unsigned flags)
{ return TAWC_RAW(TAWC_SYS_getrandom, (long)buf, (long)n, flags, 0, 0, 0); }
