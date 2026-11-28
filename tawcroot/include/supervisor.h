/* Per-process supervisor bootstrap, shared by the top-level entry
 * (tawcroot_rootfs_init) and --exec-child (loader_exec.c): rootfs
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

/* The top-level entry's bootstrap (main.c, and the testhost rootfs
 * smoke): parse the -b specs, derive the link store next to `rootfs`,
 * tawcroot_supervisor_init, sweep stray link-store temps, then
 * no_new_privs and the dispatch-derived seccomp filter (both carry over
 * execve). Exits 80 (-r not absolute), 84 (bad -b), 86 (no_new_privs),
 * 88 (filter install), 89 (too many traps), or as above. */
void tawcroot_rootfs_init(const char *rootfs,
                          const char *const *bind_specs, size_t n_binds);

/* Parse a `-b` spec "src:dst[:ro]" into NUL-terminated src and dst
 * buffers and the read-only flag. Returns 0 / -EINVAL. */
long tawcroot_parse_bind_spec(const char *spec, char *src_buf, size_t src_cap,
                              char *dst_buf, size_t dst_cap, int *ro_out);
