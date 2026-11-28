/* Guest-visible SIGSYS state that the kernel never holds, for
 * syscalls_control.c:
 *
 *   - "blocked": per thread, whether the guest's mask holds SIGSYS. The
 *     real mask never does, or the next trap would kill the process.
 *   - "action": the guest's process-wide sigaction(SIGSYS); the real
 *     one stays our handler.
 *
 * Pure (no syscalls), async-signal-safe, thread-safe. */

#ifndef TAWCROOT_SIGNAL_SHADOW_H
#define TAWCROOT_SIGNAL_SHADOW_H

#include <stddef.h>

/* Size of the kernel struct sigaction at sigsetsize=8 — must match
 * what handle_rt_sigaction copies between guest and shadow. Both
 * x86_64 and aarch64 define SA_RESTORER, so the kernel layout is
 * handler (8) + flags (8) + restorer (8) + mask (8) = 32 on both. */
#if defined(__x86_64__) || defined(__aarch64__)
# define TAWC_KERN_SIGACTION_SIZE 32
#else
# error "unsupported arch"
#endif

/* Per-thread "blocked" shadow, keyed by kernel tid. Unknown tids read
 * 0. A thread only writes its own tid. A full table drops new entries
 * (their readback then omits SIGSYS). */
#define TAWC_SIGSHADOW_TIDS 256
int  tawc_sigshadow_blocked_get(int tid);
void tawc_sigshadow_blocked_set(int tid, int blocked);

/* Process-global sigaction shadow. _get fills `out` with exactly
 * TAWC_KERN_SIGACTION_SIZE bytes from the most recent _set, or all
 * zeros if no guest sigaction(SIGSYS) has ever happened (BSS-zero
 * default — also matches a kernel SIG_DFL action, which is what the
 * guest expects to read back as the pre-call disposition). _set
 * publishes a new TAWC_KERN_SIGACTION_SIZE-byte snapshot. */
void tawc_sigshadow_action_get(void *out);
void tawc_sigshadow_action_set(const void *in);

/* Reset all state to "fresh process". For tests. */
void tawc_sigshadow_reset(void);

#endif
