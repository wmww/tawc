/* Dispatch table storage + lookup.
 *
 * The table is a fixed-size flat C array. After init it is treated as
 * immutable (handlers stored once, never mutated) so the SIGSYS handler
 * can read it without locking. See notes/tawcroot/sigsys-handler.md "Threading and
 * `vfork` invariants".
 */

#include <stddef.h>
#include <stdint.h>

#include "chroot.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "identity.h"
#include "io.h"
#include "raw_sys.h"
#include "seqlock.h"
#include "syscalls_control.h"
#include "exec_handler.h"
#include "syscalls_fs.h"
#include "syscalls_socket.h"
#include "syscalls_wait.h"
#include "ipc.h"
#include "sysnr.h"
#include "uts.h"

static tawcroot_handler_fn g_dispatch[TAWCROOT_DISPATCH_MAX];

#define MAX_PREDS 40
static struct {
	int                nr;
	tawcroot_trap_pred p;
} g_preds[MAX_PREDS];
static size_t g_n_preds;

long tawcroot_deny_enosys(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)args;
	(void)uc;
	return TAWC_ENOSYS;
}

long tawcroot_deny_eperm(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)args;
	(void)uc;
	return TAWC_EPERM;
}

static void die(const char *what, int nr, int code)
{
	tawc_io_str("tawcroot: dispatch: ");
	tawc_io_str(what);
	tawc_io_str(" ");
	tawc_io_dec(nr);
	tawc_io_str("\n");
	tawc_exit_group(code);
}

void tawcroot_dispatch_install(int nr, tawcroot_handler_fn fn)
{
	if (nr < 0 || nr >= TAWCROOT_DISPATCH_MAX) die("nr out of range", nr, 70);
	/* Two registrars for one number is a programming error. */
	if (g_dispatch[nr] && g_dispatch[nr] != fn) die("collision on", nr, 71);
	g_dispatch[nr] = fn;
}

static void add_pred(int nr, tawcroot_trap_pred p, int arg)
{
	int per_nr = 0;
	for (size_t i = 0; i < g_n_preds; i++) {
		if (g_preds[i].nr != nr) continue;
		if (g_preds[i].p.op == p.op && g_preds[i].p.arg == p.arg &&
		    g_preds[i].p.k == p.k && g_preds[i].p.lo == p.lo &&
		    g_preds[i].p.hi == p.hi)
			return;  /* re-registration */
		per_nr++;
	}
	if (!tawcroot_dispatch_get(nr) || per_nr >= TAWCROOT_TRAP_PREDS ||
	    g_n_preds >= MAX_PREDS || arg < 0 || arg > 5)
		die("bad trap predicate for", nr, 72);
	g_preds[g_n_preds].nr = nr;
	g_preds[g_n_preds].p  = p;
	g_n_preds++;
}

void tawcroot_dispatch_trap_if(int nr, int op, int arg, uint32_t k)
{
	if (op != TAWC_TRAP_ARG_GE && op != TAWC_TRAP_ARG_EQ &&
	    op != TAWC_TRAP_ARG_BITS_CLEAR)
		die("bad trap predicate for", nr, 72);
	add_pred(nr, (tawcroot_trap_pred){ .op = (uint8_t)op,
					   .arg = (uint8_t)arg, .k = k }, arg);
}

void tawcroot_dispatch_trap_if_outside(int nr, int arg, uintptr_t lo,
				       uintptr_t hi)
{
	if (lo == 0 || hi <= lo ||
	    ((uint64_t)lo >> 32) != ((uint64_t)(hi - 1) >> 32))
		die("bad trap range for", nr, 72);
	add_pred(nr, (tawcroot_trap_pred){
			     .op = TAWC_TRAP_ARG_NONNULL_OUTSIDE,
			     .arg = (uint8_t)arg, .lo = lo, .hi = hi }, arg);
}

void tawcroot_dispatch_trap(int nr, struct tawcroot_trap *out)
{
	out->nr = nr;
	out->n_preds = 0;
	for (size_t i = 0; i < g_n_preds; i++)
		if (g_preds[i].nr == nr)
			out->preds[out->n_preds++] = g_preds[i].p;
}

tawcroot_handler_fn tawcroot_dispatch_get(int nr)
{
	if (nr < 0 || nr >= TAWCROOT_DISPATCH_MAX) return 0;
	return g_dispatch[nr];
}

void tawcroot_dispatch_init(void)
{
	tawc_seq_init();
	tawcroot_identity_register();
	tawcroot_fs_register();
	tawcroot_fd_register();
	tawcroot_control_register();
	tawcroot_exec_register();
	tawcroot_socket_register();
	tawcroot_chroot_register();
	tawcroot_wait_register();
	tawcroot_ipc_register();
	tawcroot_uts_register();

	/* close traps only at or above the reserved floor (fdtab.h): the
	 * closefrom loops of fork+exec callers stay off the handler, and
	 * fds reserved after install are still covered. Fds are unsigned
	 * int to the kernel, so a negative one traps too (and gets EBADF
	 * from the forwarded close). */
	tawcroot_dispatch_trap_if(TAWC_SYS_close, TAWC_TRAP_ARG_GE, 0,
				  TAWCROOT_RESERVED_FD_BASE);

}

size_t tawcroot_dispatch_trap_list(int *out, size_t out_cap)
{
	size_t n = 0;
	for (int nr = 0; nr < TAWCROOT_DISPATCH_MAX; nr++) {
		if (!g_dispatch[nr]) continue;
		if (n < out_cap) out[n] = nr;
		n++;
	}
	return n;
}
