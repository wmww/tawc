/* Pure helpers for the getdents64 filters (syscalls_fd.c): hiding
 * tawcroot's reserved fds from /proc/<pid>/fd listings, d_type fixups
 * for hardlink emulation, and the legacy getdents repack. */

#pragma once

#include <stddef.h>

/* 1 iff the dirfd readlink `link[0..n)` (no NUL needed) is
 * /proc/<pid>/fd or /proc/<pid>/task/<tid>/fd — the kernel always
 * spells the pid numerically. The gate for compacting a listing. */
int tawcroot_dirent_filter_is_proc_fd_link(const char *link, long n);

/* Returns 1 if `name` (NUL-terminated) is a strict decimal integer
 * (no leading sign, no spaces) whose value appears in
 * `reserved_fds[0..n_reserved)`. Caller passes the reserved table
 * directly so tests can control it. */
int tawcroot_dirent_filter_dname_is_reserved(const char *name,
					     const int *reserved_fds,
					     size_t n_reserved);

/* Parse `name` (NUL-terminated) as a strict decimal fd number, the
 * shape /proc/<pid>/fd entries have. Returns 1 and stores the value in
 * *out on success; 0 for anything that isn't a bare decimal in
 * [0, INT_MAX] (including "." and ".."). Used by the close_range
 * emulation to turn a dirent listing back into fd numbers. */
int tawcroot_dirent_filter_dname_to_fd(const char *name, int *out);

/* Compact a linux_dirent64 buffer in place, dropping entries whose
 * d_name parses to a reserved fd. Returns the new byte length
 * (0 <= rv <= n). The buffer is guest memory, so records are sanity-
 * checked (reclen bounds, name NUL inside the record). On a malformed
 * dirent the function bails: if nothing was dropped yet the buffer is
 * untouched and the original length is returned; otherwise the
 * compacted prefix length is returned and the malformed tail dropped.
 *
 * Layout of linux_dirent64:
 *   u64  d_ino    (offset 0)
 *   s64  d_off    (offset 8)
 *   u16  d_reclen (offset 16)
 *   u8   d_type   (offset 18)
 *   char d_name[] (offset 19)
 * d_name is NUL-terminated within d_reclen bytes (kernel guarantees). */
long tawcroot_dirent_filter_compact(void *buf, long n,
				    const int *reserved_fds,
				    size_t n_reserved);

/* 1 iff some record of a linux_dirent64 buffer is DT_LNK or DT_UNKNOWN
 * (or malformed): the only records either filter touches, since procfs
 * types fd entries DT_LNK. 0 lets a listing skip classification. */
int tawcroot_dirent_filter_may_filter(const void *buf, long n);

/* Rewrite d_type DT_LNK → DT_UNKNOWN in a linux_dirent64 buffer, in
 * place (hardlink emulation: emulated names are symlinks on disk, but
 * DT_LNK would let type-trusting walkers — find's FTS_NOSTAT, fd,
 * ripgrep — classify them without ever statting into the fixed-up
 * stat handlers). DT_UNKNOWN forces the lstat. Applied to rootfs-view
 * directories only, and it degrades every symlink's d_type there —
 * the accepted cost. Same malformed-record bail as compact, except no
 * bytes ever move, so the return is always `n`. */
long tawcroot_dirent_filter_delink_types(void *buf, long n);

/* Repack a linux_dirent64 buffer into legacy x86_64 linux_dirent
 * layout, in place (legacy getdents(2) emulation). Works because both
 * layouts yield the same reclen for the same name — ALIGN(20+namelen,8)
 * — and legacy d_ino/d_off are 64-bit on x86_64, so only the tail of
 * each record changes: the name region shifts left one byte (19 → 18)
 * and d_type moves to the record's LAST byte (reclen-1). Malformed-
 * record bail: already-converted records ARE valid legacy records, but
 * the remaining tail is still 64-layout, so the converted prefix
 * length is returned and the tail dropped (0 if the first record is
 * malformed). */
long tawcroot_dirent_filter_repack_legacy(void *buf, long n);
