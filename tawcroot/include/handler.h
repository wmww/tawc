/* SIGSYS handler (handler.c). The observation slot is a testhost-only
 * hatch: the foundation smoke reads it after a trap to check what the
 * handler saw. */

#pragma once

#include <stdint.h>
#include <stddef.h>

typedef struct {
	uint64_t calls;
	long     last_nr;
	long     last_arg0;
	uintptr_t last_call_addr;   /* siginfo_t::si_call_addr */
	uintptr_t last_resume_pc;   /* mcontext_t resume PC    */
	int      last_si_code;
	int      last_si_arch;
} tawcroot_handler_obs;

/* Install the SIGSYS handler. Returns 0 / -errno (raw syscall). */
long tawcroot_install_handler(void);

/* The most recent trap's observation. Single-threaded testhost only. */
#ifdef TAWCROOT_TESTHOST
void tawcroot_handler_observe(tawcroot_handler_obs *out);
#endif
