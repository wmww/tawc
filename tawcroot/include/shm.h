/* POSIX `/dev/shm` emulation.
 *
 * Android's /dev has no /dev/shm, and we run rootless without the
 * privilege to mount tmpfs. The SIGSYS handler intercepts path-bearing
 * syscalls under /dev/shm/ and routes them to the IPC broker (ipc.h),
 * which keeps the rootfs's name → segment table, so every process sees
 * the same names:
 *
 *   - shm_open creates a memfd-backed segment in the broker and hands
 *     the guest an fd for it: its own description where the kernel
 *     lets us reopen it, the broker's otherwise.
 *   - mmap/ftruncate/read/write/... on that fd are real syscalls on a
 *     real kernel object — no handler involvement.
 *   - unlink, link and rename act on the names; a segment lives until
 *     its last fd closes (kernel refcount).
 *   - stat/access on /dev/shm and /dev/shm/<name> are synthesized from
 *     the broker's segment.
 *
 * Narrower-mode reopens: Android SELinux denies `open` on the app's
 * own memfds, so an O_RDONLY reopen via /proc/self/fd can't get a
 * read-only description. When that happens and no other process ever
 * received the segment from the broker, and nothing in this process
 * maps it, it is migrated to an unnamed O_TMPFILE (which /proc/self/fd
 * CAN reopen): every fd of ours naming it is swapped in place, and the
 * broker's too, while the broker holds other opens of the name. A
 * segment another process holds keeps the broker's O_RDWR description.
 * Only segments that ask for a narrower mode pay the file-backing cost.
 * Guest memfds reopened via /proc/self/fd/<n> get the same treatment,
 * locally (Firefox's HaveMemfd probe + freezable regions). Migrated
 * files carry their seals in the mode bits (see
 * tawcroot_shm_seal_fcntl); enforcement is advisory.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define TAWCROOT_SHM_NAME_MAX   255

/* shm_open(name, flags, mode). Returns a guest-visible fd, or
 * -errno. Honors O_CREAT, O_EXCL, O_TRUNC, O_CLOEXEC. */
long tawcroot_shm_open(const char *name, int flags, int mode);

/* Migrate guest memfd `fd` to a file-backed segment (see top) after
 * a denied /proc/self/fd/<fd> reopen, so a retry can succeed. Returns
 * 0 on migration, -errno if `fd` isn't a memfd or isn't private. */
long tawcroot_shm_migrate_guest_memfd(int fd);

/* fcntl F_ADD_SEALS / F_GET_SEALS on a migrated file: emulated from
 * its mode bits. Returns 1 with *ret set when handled, 0 to pass the
 * call through. */
int tawcroot_shm_seal_fcntl(int fd, int op, long arg, long *ret);

/* shm_unlink, and link/rename between two names (`rflags`:
 * RENAME_NOREPLACE / RENAME_EXCHANGE). 0 / -errno. */
long tawcroot_shm_unlink(const char *name);
long tawcroot_shm_link(const char *old, const char *nw, int rename,
		       int rflags);

/* A fork child: a parent thread may have held the open lock. */
void tawcroot_shm_after_fork(void);

/* Synthesize a stat for /dev/shm itself or for /dev/shm/<name>
 * (struct stat: the kernel newfstatat layout). */
struct stat;
struct statx;
void tawcroot_shm_statx_dir(struct statx *out, unsigned int mask);
long tawcroot_shm_stat_name(const char *name, struct stat *out);
long tawcroot_shm_statx_name(const char *name, struct statx *out,
			     unsigned int mask);

/* access semantics: 0 if the dir / name exists, -ENOENT otherwise.
 * Mode bits ignored — fake-root, everything readable/writable. */
long tawcroot_shm_access_dir(void);
long tawcroot_shm_access_name(const char *name);
