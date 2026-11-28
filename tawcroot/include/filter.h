/* Build and install the tawcroot seccomp filter. */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* TRAP `trap_nrs` (any order) outside the raw-syscall stub, narrowed by
 * each nr's dispatch predicates (tawcroot_dispatch_trap_if). Returns 0
 * or -errno. */
long tawcroot_install_filter(const int *trap_nrs, size_t n_traps);

#ifdef TAWCROOT_TESTHOST
/* The foundation smoke's filter: one unconditional trap. */
long tawcroot_install_smoke_filter(int trap_syscall_nr);
#endif

/* PR_SET_NO_NEW_PRIVS, the prerequisite for unprivileged seccomp. */
long tawcroot_set_no_new_privs(void);
