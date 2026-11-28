/* Dispatch table — one function pointer per syscall number.
 *
 * The SIGSYS handler reads the trapped syscall number, looks up the
 * corresponding handler, calls it with `(args, uc)`, and writes the
 * return value back into ucontext. Empty slots return -ENOSYS — see
 * notes/tawcroot/sigsys-handler.md "SIGSYS handler" (we deliberately do NOT abort on
 * unexpected TRAP because Android's stacked filter can hand us
 * syscalls we didn't ask for, and that should soft-fail to ENOSYS).
 *
 * Table size is one larger than the highest trapped syscall number;
 * we size it conservatively to cover both arches' top numbers we care
 * about. Storage is a flat C array — no malloc, no STC, async-signal
 * safe to read from the handler.
 *
 * Handlers must themselves stay async-signal-safe: no malloc, no
 * stdio, no libc with hidden mutable state. Local stack-only state.
 */

#pragma once

#include <stddef.h>
#include <ucontext.h>

#include "arch.h"
#include "filter_build.h"

/* Above every syscall number either arch has; install aborts on a
 * larger one rather than silently never trapping it. */
#define TAWCROOT_DISPATCH_MAX 1024

typedef long (*tawcroot_handler_fn)(const tawcroot_syscall_args *args,
				    ucontext_t *uc);

void tawcroot_dispatch_install(int nr, tawcroot_handler_fn fn);

/* Narrow when an installed `nr` traps: only when the low 32 bits of
 * args[arg] are >= k (TAWC_TRAP_ARG_GE) or == k (TAWC_TRAP_ARG_EQ).
 * Several predicates on one nr trap when any holds. The filter
 * evaluates them; the handler still gets every shape the stacked
 * Android filter traps, so it must handle all arguments. */
void tawcroot_dispatch_trap_if(int nr, int op, int arg, uint32_t k);

/* The filter's view of `nr`: its predicates, none if unconditional. */
void tawcroot_dispatch_trap(int nr, struct tawcroot_trap *out);

/* Stock handlers for trapped-and-denied syscalls. -ENOSYS makes
 * callers fall back to an older syscall we do translate (openat2,
 * fchmodat2, clone3, io_uring_*); -EPERM is the proot-style lie for
 * operations whose semantics we can't honour (mount, pivot_root,
 * unshare, guest seccomp). Rationale lives at each registration. */
long tawcroot_deny_enosys(const tawcroot_syscall_args *args, ucontext_t *uc);
long tawcroot_deny_eperm(const tawcroot_syscall_args *args, ucontext_t *uc);
tawcroot_handler_fn tawcroot_dispatch_get(int nr);

/* Register every handler we ship today. Single source of
 * truth for "what's in the trap set"; the BPF filter generator reads
 * the same list. */
void tawcroot_dispatch_init(void);

/* Returns the trap-syscall list for the BPF filter generator. The caller
 * passes a buffer; we fill it with syscall numbers in ascending
 * NR order (a table scan, not install order) and return the count. The
 * list is the union of "every syscall with a non-NULL dispatch slot". */
size_t tawcroot_dispatch_trap_list(int *out, size_t out_cap);
