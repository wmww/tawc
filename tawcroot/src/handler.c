/* SIGSYS handler. Async-signal-safe by construction
 * (notes/tawcroot/sigsys-handler.md "Why the handler is
 * async-signal-safe"): reads the ucontext, dispatches, writes the
 * return value back into the saved register frame.
 *
 * rt_sigaction is issued raw. Both arches get SA_RESTORER and our
 * trampoline (arch/<arch>_stub.S): x86_64 requires one, and arm64 uses
 * sa_restorer when the flag is set. */

#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/syscall.h>

#include <linux/seccomp.h>

#include "arch.h"
#include "handler.h"
#include "io.h"
#include "raw_sys.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "rescue.h"
#include "sigalt.h"
#include "usercopy.h"

/* Match kernel `struct sigaction` layout — bionic's struct is the same
 * on both arches we care about, but we avoid <signal.h>'s sigaction
 * alias to be explicit about where each field comes from. */
struct kernel_sigaction {
	void (*k_sa_handler)(int, siginfo_t *, void *);
	unsigned long sa_flags;
	void (*sa_restorer)(void);
	uint64_t sa_mask;   /* sigsetsize=8 → exactly one u64 */
};

#ifndef SA_RESTORER
# define SA_RESTORER 0x04000000
#endif
#ifndef SA_ONSTACK
# define SA_ONSTACK 0x08000000
#endif

extern void tawcroot_sigreturn_trampoline(void);

/* Last-trap snapshot for the testhost smoke drivers, which are
 * single-threaded: plain stores, no snapshot protocol. */
#ifdef TAWCROOT_TESTHOST
static volatile tawcroot_handler_obs g_obs;
#endif

#ifndef SYS_SECCOMP
# define SYS_SECCOMP 1
#endif

static void sigsys_handler(int sig, siginfo_t *info, void *ucontext)
{
	(void)sig;

	/* Only seccomp-delivered SIGSYS carries a syscall frame; a
	 * guest-raised one would have us clobber a live register. The
	 * kernel default for SIGSYS is death; die. */
	if (info->si_code != SYS_SECCOMP) {
		tawc_io_str("tawcroot: non-seccomp SIGSYS (si_code=");
		tawc_io_dec(info->si_code);
		tawc_io_str("); dying\n");
		tawc_exit_group(128 + SIGSYS);
	}

	ucontext_t *uc = (ucontext_t *)ucontext;
	tawcroot_syscall_args args;
	tawcroot_arch_read_args(uc, &args);

	/* A thread's first trap gives it a fallback altstack (sigalt.h),
	 * so from then on no trap's frame depends on the thread's own
	 * stack — musl unmaps that before the exit(2) trap. Whatever
	 * syscall the thread happens to trap first; one compare after. */
	tawc_sigalt_ensure(&uc->uc_stack, tawc_sigalt_apply_kernel);

#ifdef TAWCROOT_TESTHOST
	/* Bionic's si_* macros expand to _sifields paths: don't reuse
	 * the names for locals. */
	int   sc_code     = info->si_code;
	void *sc_addr     = info->si_call_addr;
	int   sc_arch     = info->si_arch;
	g_obs.last_nr         = args.nr;
	g_obs.last_arg0       = args.a;
	g_obs.last_call_addr  = (uintptr_t)sc_addr;
	g_obs.last_resume_pc  = tawcroot_arch_resume_pc(uc);
	g_obs.last_si_code    = sc_code;
	g_obs.last_si_arch    = sc_arch;
	g_obs.calls          += 1;
#endif

	/* Unregistered numbers (traps only Android's filter asked for)
	 * get -ENOSYS; see dispatch.h. */
	long rv = tawcroot_dispatch_call(&args, uc);
#ifdef TAWCROOT_TRACE
	{
		/* Build the trace line into a stack buffer and emit in one
		 * write so fd 1 / fd 2 don't interleave with our debug output.
		 * Format: "[t] pid=<pid> nr=<nr> a=<a> rv=<rv>\n". */
		char line[96];
		size_t li = 0;
		long pid = TAWC_RAW(TAWC_SYS_getpid, 0, 0, 0, 0, 0, 0);
		(void)tawc_str_append(line, sizeof line, &li, "[t] pid=");
		(void)tawc_str_append_dec(line, sizeof line, &li, pid);
		(void)tawc_str_append(line, sizeof line, &li, " nr=");
		(void)tawc_str_append_dec(line, sizeof line, &li, args.nr);
		(void)tawc_str_append(line, sizeof line, &li, " a=");
		(void)tawc_str_append_dec(line, sizeof line, &li, args.a);
		(void)tawc_str_append(line, sizeof line, &li, " rv=");
		(void)tawc_str_append_dec(line, sizeof line, &li, rv);
		(void)tawc_str_append(line, sizeof line, &li, "\n");
		TAWC_RAW(TAWC_SYS_write, 2, (long)line, (long)li, 0, 0, 0);
	}
#endif
	tawcroot_arch_write_return(uc, rv);
}

#ifdef TAWCROOT_TESTHOST
void tawcroot_handler_observe(tawcroot_handler_obs *out)
{
	tawcroot_handler_obs s;
	s.calls          = g_obs.calls;
	s.last_nr        = g_obs.last_nr;
	s.last_arg0      = g_obs.last_arg0;
	s.last_call_addr = g_obs.last_call_addr;
	s.last_resume_pc = g_obs.last_resume_pc;
	s.last_si_code   = g_obs.last_si_code;
	s.last_si_arch   = g_obs.last_si_arch;
	__asm__ __volatile__("" ::: "memory");
	*out = s;
}
#endif

long tawcroot_install_handler(void)
{
	struct kernel_sigaction sa;
	sa.k_sa_handler = sigsys_handler;
	/* SA_ONSTACK: land the ~6 KiB signal frame + handler chain on the
	 * guest thread's sigaltstack when it has one; the kernel silently
	 * falls back to the current stack when it doesn't. This is what
	 * lets small-stack runtimes work at all — Go issues syscalls from
	 * 2 KiB goroutine stacks and installs a 32 KiB altstack per M.
	 * handle_sigaltstack keeps guest altstacks big enough for us. */
	sa.sa_flags     = SA_SIGINFO | SA_RESTORER | SA_ONSTACK;
	sa.sa_restorer  = tawcroot_sigreturn_trampoline;
	/* Mask every signal while we run: a guest handler interrupting
	 * us would trap with SIGSYS blocked, which the kernel turns into
	 * a kill (bash's SIGCHLD handler during our rt_sigprocmask, in
	 * pacman-key). */
	sa.sa_mask      = ~(uint64_t)0;

	/* sigsetsize = 8 (size of kernel sigset_t on lp64). */
	return tawc_rt_sigaction(SIGSYS, &sa, NULL, 8);
}
