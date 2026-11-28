/* Dispatch table: one handler per syscall number, plus optional filter
 * predicates. Written at init only, so the SIGSYS handler reads it
 * without locking.
 *
 * Unregistered numbers dispatch to -ENOSYS rather than aborting:
 * Android's stacked filter can trap syscalls we never asked for
 * (notes/tawcroot/sigsys-handler.md "SIGSYS handler").
 *
 * Handlers must stay async-signal-safe: no malloc, no stdio, no libc
 * with hidden state, stack-local state only. */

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

/* Register every handler: the single source of truth for the trap
 * set, which the filter reads. */
void tawcroot_dispatch_init(void);

/* Fill `out` with every registered number, ascending; returns the
 * total count, which may exceed `out_cap`. */
size_t tawcroot_dispatch_trap_list(int *out, size_t out_cap);
