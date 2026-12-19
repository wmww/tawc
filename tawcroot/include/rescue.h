/* Lazy CAP_DAC_OVERRIDE emulation for the fake root.
 *
 * tawcroot fakes uid 0, but the kernel sees the app uid on every real
 * syscall and `untrusted_app` never holds CAP_DAC_OVERRIDE. A mode
 * that denies the *owner* therefore blocks the guest's "root" too:
 * `chmod 555 / && mkdir /x` fails EACCES where real root succeeds.
 * proot's fake_id0 solved this by chmod-ing every path component to
 * u+rw(x) before *every* path syscall and restoring at syscall exit.
 * We do the same thing, but only on the error path — the happy path
 * must not pay for it.
 *
 * Shape: one wrapper at the dispatch call site
 * (`tawcroot_dispatch_call`, used by the SIGSYS handler and by the
 * hosted tests). When a handler returns -EACCES at virtual euid 0, the
 * wrapper claims a per-thread slot and re-runs it; the path translator
 * drops each route it produces (base fd + suffix) into that slot. The
 * wrapper then widens the app-owned inodes along those routes and
 * re-runs again, a few rounds while that makes progress, and restores
 * the old modes in reverse order whatever the result. New path
 * handlers are covered without touching this file; only the
 * leaf-access table is per-syscall.
 *
 * See notes/tawcroot/path-translation.md §"DAC override".
 */

#pragma once

#include <ucontext.h>

#include "arch.h"

/* Dispatch one trapped syscall through the rescue wrapper. Returns
 * -ENOSYS when no handler is registered. */
long tawcroot_dispatch_call(const tawcroot_syscall_args *args,
			    ucontext_t *uc);

/* Record a translated route for the in-flight syscall. Called by the
 * path translator; a no-op unless the calling thread is being rescued.
 * `path` is the suffix relative to `base_fd`; "" means base_fd itself.
 * Over-long paths and more routes than the fixed cap mark the call
 * unrescuable rather than truncating. */
void tawcroot_rescue_note(int base_fd, const char *path);

/* tawcroot_open_in_view() with the same lazy DAC override around it,
 * for callers outside the dispatch wrapper — the --exec-child loader,
 * which re-opens the guest binary (and its PT_INTERP / shebang
 * interpreters) by path in a fresh process. Without it a `--x--x--x`
 * binary that handle_execve just rescued would fail again on the far
 * side of the re-exec. Passes straight through when the caller already
 * holds a slot. */
long tawcroot_rescue_open_in_view(const char *guest_path);

/* Restore any modes widened for the in-flight syscall and give up the
 * slot. Handlers that hand control away without returning to the
 * wrapper must call this first — today that is execve/execveat, whose
 * commit step execveat()s and never comes back (from a vfork child,
 * into memory the parent keeps). A no-op outside a rescue. */
void tawcroot_rescue_restore(void);

/* The re-run handler sees widened modes on the inodes the rescue
 * touched. guest_mode gives the st_mode to report for one (`mode`
 * unchanged for any other). chmod is fchmodat(fd, path, mode) for the
 * guest: in a rescue it puts the borrowed modes back first, or the
 * restore would undo it, or find the way to inodes below cut off. */
unsigned int tawcroot_rescue_guest_mode(unsigned long dev, unsigned long ino,
					unsigned int mode);
long tawcroot_rescue_chmod(int fd, const char *path, unsigned int mode);

/* True while the calling thread is inside a rescue re-run. */
int tawcroot_rescue_active(void);

/* For a handoff's post phase: the handed-off call failed `rv`; when that
 * is -EACCES at virtual euid 0, re-run `orig`'s handler through the
 * rescue (it then completes in the handler). Otherwise returns rv. */
long tawcroot_rescue_retry(const tawcroot_syscall_args *orig,
			   ucontext_t *uc, long rv);
