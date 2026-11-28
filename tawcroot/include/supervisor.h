/* Per-process supervisor bootstrap, shared by the top-level entry
 * (main.c prod_rootfs_init) and --exec-child (loader_exec.c): rootfs
 * view, bind table, shm table, linkstore, dispatch table, SIGSYS
 * handler, signal mask, /proc/self/exe stash. The top-level entry also
 * sets no_new_privs and installs the seccomp filter afterwards; both
 * carry over execve.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct tawcroot_supervisor_args {
	/* Absolute host path to the rootfs; canonicalised (via
	 * /proc/self/fd) and copied during init. */
	const char *rootfs_host_path;

	/* n_binds (host src, guest dst, read-only) triples. */
	const char *const   *bind_src;
	const char *const   *bind_dst;
	const unsigned char *bind_ro;
	size_t               n_binds;

	/* Hardlink-emulation store (linkstore.h), or NULL for none. The
	 * top-level entry derives it from -r; --exec-child gets the
	 * original through exec_state (a guest chroot moves the rootfs,
	 * not the store). */
	const char *store_host_path;

	/* Inherited /dev/shm table (open memfds) to re-register; empty at
	 * the top-level entry. */
	const char *const *shm_names;
	const int        *shm_fds;
	size_t              n_shm;

	/* Signal mask to install (never SIGSYS): 0 at the top-level entry,
	 * the guest's pre-exec mask in --exec-child. */
	uint64_t sigmask;
};

/* On failure exit_groups with:
 *   90  open rootfs failed
 *   91  reserve rootfs fd failed
 *   92  usercopy probe failed
 *   93  bind add failed (some entry)
 *   94  install handler failed
 *   95  shm register failed (some entry)
 */
void tawcroot_supervisor_init(const struct tawcroot_supervisor_args *args);
