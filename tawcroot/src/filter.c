/* Install the tawcroot seccomp filter (shape: filter_build.c). */

#include <stddef.h>
#include <stdint.h>

#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>

#include "arch.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "filter.h"
#include "filter_build.h"
#include "raw_sys.h"
#include "stack_budget.h"

/* Init-only: runs on tawcroot's own full-size stack. */
TAWCROOT_FRAME_CAP_EXEMPT

/* The label right after the stub's SYSCALL/SVC: the kernel reports
 * the return address (pt_regs ip/pc after the instruction) as
 * seccomp_data.instruction_pointer. notes/tawcroot/sigsys-handler.md
 * "Issuing host syscalls from the handler". */
extern char tawcroot_raw_syscall_ret[];

#define MAX_TRAPS 512

long tawcroot_set_no_new_privs(void)
{
	return tawc_prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
}

#ifdef TAWCROOT_TESTHOST
long tawcroot_install_smoke_filter(int trap_syscall_nr)
{
	int one[1] = { trap_syscall_nr };
	return tawcroot_install_filter(one, 1);
}
#endif

long tawcroot_install_filter(const int *trap_nrs, size_t n_traps)
{
	if (n_traps > MAX_TRAPS) return TAWC_E2BIG;
	/* Sorted and deduplicated, with each nr's dispatch predicates. */
	struct tawcroot_trap traps[MAX_TRAPS];
	size_t n = 0;
	for (size_t i = 0; i < n_traps; i++) {
		int nr = trap_nrs[i];
		size_t at = n;
		while (at > 0 && traps[at - 1].nr > nr) at--;
		if (at > 0 && traps[at - 1].nr == nr) continue;
		for (size_t j = n; j > at; j--) traps[j] = traps[j - 1];
		tawcroot_dispatch_trap(nr, &traps[at]);
		n++;
	}

	struct sock_filter prog[BPF_MAXINSNS];
	long len = tawcroot_build_filter(
		prog, BPF_MAXINSNS, traps, n,
		(uint64_t)(uintptr_t)&tawcroot_raw_syscall_ret[0],
		TAWCROOT_AUDIT_ARCH);
	if (len < 0) return len;
	struct sock_fprog fprog = { .len = (unsigned short)len, .filter = prog };
	return tawc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &fprog);
}
