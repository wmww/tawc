/* Android-untrusted_app-shape seccomp prefilter for the rootfs smoke
 * (tests/handler/test_rootfs_smoke.c):
 *
 *   wrap [--include-legacy-x86_64] [--xperm-tcgets2] [--no-statx] -- CHILD...
 *
 * Sets NO_NEW_PRIVS, installs the filter, execs CHILD; the filter
 * stacks under tawcroot's own. No SIGSYS handler is installed, so a
 * trapped syscall before tawcroot's handler is up (or from tawcroot's
 * own raw calls, which bypass its IP allowlist only for its own filter)
 * kills the process, as on Android.
 *
 *   always                    RET_TRAP openat2, faccessat2, clone3,
 *                             close_range (absent from policies older
 *                             than the kernel/API that added them)
 *   --include-legacy-x86_64   RET_TRAP the lp64 legacy NRs bionic only
 *                             allows for lp32 (a modelled subset; the
 *                             real filter is covered by prodenv)
 *   --xperm-tcgets2           RET_ERRNO(EACCES) for the termios2 ioctls,
 *                             like untrusted_app's devpts ioctl xperms
 *   --no-statx                RET_ERRNO(ENOSYS) for statx: a pre-4.11
 *                             kernel (wmww/tawc#30); guest statx still
 *                             reaches tawcroot because TRAP outranks
 *                             ERRNO
 *
 * execve/execveat and the wrapper's own setup syscalls are never
 * trapped (the wrapper would die before exec). */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

#if defined(__aarch64__)
# define WRAP_AUDIT_ARCH      AUDIT_ARCH_AARCH64
# define WRAP_NR_openat2      437
# define WRAP_NR_faccessat2   439
# define WRAP_NR_clone3       435
# define WRAP_NR_close_range  436
# define WRAP_NR_ioctl         29
# define WRAP_NR_statx        291
#elif defined(__x86_64__)
# define WRAP_AUDIT_ARCH      AUDIT_ARCH_X86_64
# define WRAP_NR_openat2      437
# define WRAP_NR_faccessat2   439
# define WRAP_NR_clone3       435
# define WRAP_NR_close_range  436
# define WRAP_NR_ioctl         16
# define WRAP_NR_statx        332
/* Legacy lp64 subset; select/pipe/eventfd/... traps are covered by
 * hosted tests and prodenv instead. */
# define WRAP_NR_access       21
# define WRAP_NR_open         2
# define WRAP_NR_chmod        90
# define WRAP_NR_chown        92
# define WRAP_NR_mkdir        83
# define WRAP_NR_rmdir        84
# define WRAP_NR_unlink       87
# define WRAP_NR_symlink      88
# define WRAP_NR_link         86
# define WRAP_NR_rename       82
# define WRAP_NR_readlink     89
# define WRAP_NR_stat         4
# define WRAP_NR_lstat        6
# define WRAP_NR_epoll_wait   232
#else
# error "unsupported arch"
#endif

#define BPF_S(_code, _k)            ((struct sock_filter){ (_code), 0, 0, (_k) })
#define BPF_J(_code, _k, _jt, _jf)  ((struct sock_filter){ (_code), (_jt), (_jf), (_k) })

static long sys_seccomp(unsigned int op, unsigned int flags, void *args)
{
	return syscall(SYS_seccomp, op, flags, args);
}

/* termios2 ioctl numbers (asm-generic, identical on x86_64 and aarch64). */
#define WRAP_TCGETS2   0x802C542AU
#define WRAP_TCSETS2   0x402C542BU
#define WRAP_TCSETSW2  0x402C542CU
#define WRAP_TCSETSF2  0x402C542DU

static bool install_filter(bool include_legacy_x86_64,
                           bool xperm_tcgets2, bool no_statx)
{
	int trap_nrs[64];
	const size_t trap_cap = sizeof trap_nrs / sizeof trap_nrs[0];
	size_t n = 0;

#define WRAP_PUSH(_nr) do {                                              \
		if (n >= trap_cap) {                                     \
			fprintf(stderr,                                  \
				"wrap: trap_nrs[%zu] overflow at %s\n",  \
				trap_cap, #_nr);                         \
			return false;                                    \
		}                                                        \
		trap_nrs[n++] = (_nr);                                   \
	} while (0)

	WRAP_PUSH(WRAP_NR_openat2);
	WRAP_PUSH(WRAP_NR_faccessat2);
	WRAP_PUSH(WRAP_NR_clone3);
	WRAP_PUSH(WRAP_NR_close_range);

#if defined(__x86_64__)
	if (include_legacy_x86_64) {
		WRAP_PUSH(WRAP_NR_access);
		WRAP_PUSH(WRAP_NR_open);
		WRAP_PUSH(WRAP_NR_chmod);
		WRAP_PUSH(WRAP_NR_chown);
		WRAP_PUSH(WRAP_NR_mkdir);
		WRAP_PUSH(WRAP_NR_rmdir);
		WRAP_PUSH(WRAP_NR_unlink);
		WRAP_PUSH(WRAP_NR_symlink);
		WRAP_PUSH(WRAP_NR_link);
		WRAP_PUSH(WRAP_NR_rename);
		WRAP_PUSH(WRAP_NR_readlink);
		WRAP_PUSH(WRAP_NR_stat);
		WRAP_PUSH(WRAP_NR_lstat);
		WRAP_PUSH(WRAP_NR_epoll_wait);
	}
#else
	(void)include_legacy_x86_64;
#endif
#undef WRAP_PUSH

	/* arch check, load nr, optional ERRNO blocks, then a JEQ/TRAP pair
	 * per trapped nr, default ALLOW. */
	struct sock_filter prog[256];
	size_t i = 0;
	prog[i++] = BPF_S(BPF_LD | BPF_W | BPF_ABS, 4);
	prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K, WRAP_AUDIT_ARCH, 1, 0);
	prog[i++] = BPF_S(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
	prog[i++] = BPF_S(BPF_LD | BPF_W | BPF_ABS, 0);

	if (xperm_tcgets2) {
		/*   0  JEQ ioctl, jt=0, jf=8   ; not ioctl -> trap loop
		 *   1  LD args[1] low
		 *   2-5 JEQ TC*2 -> slot 8
		 *   6  LD nr (A was clobbered)
		 *   7  JA +1
		 *   8  RET ERRNO|EACCES */
		uint32_t eacces = SECCOMP_RET_ERRNO | (13U & SECCOMP_RET_DATA);
		prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K,
		                  (uint32_t)WRAP_NR_ioctl, 0, 8);
		prog[i++] = BPF_S(BPF_LD | BPF_W | BPF_ABS, 24);
		prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K,
		                  WRAP_TCGETS2,  5, 0);
		prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K,
		                  WRAP_TCSETS2,  4, 0);
		prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K,
		                  WRAP_TCSETSW2, 3, 0);
		prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K,
		                  WRAP_TCSETSF2, 2, 0);
		prog[i++] = BPF_S(BPF_LD | BPF_W | BPF_ABS, 0); /* reload nr */
		prog[i++] = BPF_S(BPF_JMP | BPF_JA, 1);
		prog[i++] = BPF_S(BPF_RET | BPF_K, eacces);
	}

	if (no_statx) {
		prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K,
		                  (uint32_t)WRAP_NR_statx, 0, 1);
		prog[i++] = BPF_S(BPF_RET | BPF_K,
		                  SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA));
	}

	for (size_t t = 0; t < n; t++) {
		prog[i++] = BPF_J(BPF_JMP | BPF_JEQ | BPF_K,
		                  (uint32_t)trap_nrs[t], 0, 1);
		prog[i++] = BPF_S(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
	}
	prog[i++] = BPF_S(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

	struct sock_fprog fprog = {
		.len = (unsigned short)i,
		.filter = prog,
	};
	if (sys_seccomp(SECCOMP_SET_MODE_FILTER, 0, &fprog) != 0) {
		fprintf(stderr, "wrap: seccomp(SET_MODE_FILTER) failed: %s\n",
		        strerror(errno));
		return false;
	}
	return true;
}

int main(int argc, char **argv)
{
	bool include_legacy = false;
	bool xperm_tcgets2 = false;
	bool no_statx = false;
	int i = 1;
	for (; i < argc; i++) {
		if (strcmp(argv[i], "--include-legacy-x86_64") == 0) {
			include_legacy = true;
		} else if (strcmp(argv[i], "--xperm-tcgets2") == 0) {
			xperm_tcgets2 = true;
		} else if (strcmp(argv[i], "--no-statx") == 0) {
			no_statx = true;
		} else if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		} else {
			break;
		}
	}
	if (i >= argc) {
		fprintf(stderr,
		        "usage: wrap [--include-legacy-x86_64] "
		        "[--xperm-tcgets2] [--no-statx] [--] <child> [args...]\n");
		return 2;
	}

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		fprintf(stderr, "wrap: PR_SET_NO_NEW_PRIVS failed: %s\n",
		        strerror(errno));
		return 2;
	}
	if (!install_filter(include_legacy, xperm_tcgets2, no_statx)) return 2;

	execv(argv[i], &argv[i]);
	/* execv only returns on failure. */
	fprintf(stderr, "wrap: execv(%s): %s\n", argv[i], strerror(errno));
	return 2;
}
