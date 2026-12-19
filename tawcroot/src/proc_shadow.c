/* See include/proc_shadow.h for the public surface and rationale. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "ipc.h"
#include "loader_map.h"
#include "path.h"
#include "path_scratch.h"
#include "proc_shadow.h"
#include "raw_sys.h"
#include "syscalls_fs.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

/* Could a /proc-relative leaf name a shadow? First chars of bus/, cwd,
 * self/, stat, sys/, task/, maps, exe, loadavg, uptime, version and
 * <tid>/; everything else skips the dirfd readlink. */
int tawcroot_could_be_proc_relative(const char *p)
{
	char c = p[0];
	return c == 'b' || c == 'c' || c == 's' || c == 't' || c == 'm' ||
	       c == 'e' || c == 'l' || c == 'u' || c == 'v' ||
	       (c >= '0' && c <= '9');
}


/* 1 iff `n` is our TGID or one of our TIDs (the `Tgid:` line of
 * /proc/<n>/status). Our TGID costs no syscall; not cached otherwise. */
static int is_my_tid(long n)
{
	if (n <= 0 || n > 0x7fffffff) return 0;
	long mypid = TAWC_RAW(TAWC_SYS_getpid, 0, 0, 0, 0, 0, 0);
	if (n == mypid) return 1;

	char path[64];
	size_t pos = 0;
	if (tawc_str_append(path, sizeof path, &pos, "/proc/") ||
	    tawc_str_append_dec(path, sizeof path, &pos, n) ||
	    tawc_str_append(path, sizeof path, &pos, "/status"))
		return 0;

	long fd = tawc_openat(AT_FDCWD, path,
			      O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) return 0;
	char buf[512];
	long r = tawc_read((int)fd, buf, sizeof buf - 1);
	tawc_close((int)fd);
	if (r <= 0) return 0;
	buf[r] = 0;

	/* "Tgid:" is within the first lines, at the start of a line. */
	const char *p = buf;
	while (*p) {
		if ((p == buf || p[-1] == '\n') &&
		    p[0] == 'T' && p[1] == 'g' && p[2] == 'i' &&
		    p[3] == 'd' && p[4] == ':') {
			p += 5;
			while (*p == ' ' || *p == '\t') p++;
			long parsed = 0;
			while (*p >= '0' && *p <= '9') {
				parsed = parsed * 10 + (*p - '0');
				p++;
			}
			return parsed == mypid;
		}
		while (*p && *p != '\n') p++;
		if (*p == '\n') p++;
	}
	return 0;
}

/* For a /proc-relative "self/<x>", "thread-self/<x>" or "<tid>/<x>",
 * with an optional "task/<tid>/" after it, return "<x>" and set
 * *tid_out to the effective tid: -1 for self/thread-self (every
 * synthesized target is per-process, so the thread doesn't matter),
 * else the innermost numeric tid. Ownership is left to resolve_mine()
 * so callers that don't care skip the status read. NULL when the shape
 * doesn't match. */
static const char *strip_pid_prefix_rel(const char *t, long *tid_out)
{
	*tid_out = -1;
	const char *after_pid;
	if (t[0] == 's' && t[1] == 'e' && t[2] == 'l' && t[3] == 'f' &&
	    t[4] == '/') {
		after_pid = t + 5;
	} else if (t[0] == 't' && t[1] == 'h' && t[2] == 'r' &&
		   t[3] == 'e' && t[4] == 'a' && t[5] == 'd' &&
		   t[6] == '-' && t[7] == 's' && t[8] == 'e' &&
		   t[9] == 'l' && t[10] == 'f' && t[11] == '/') {
		after_pid = t + 12;
	} else if (t[0] >= '0' && t[0] <= '9') {
		long n = 0;
		const char *p = t;
		while (*p >= '0' && *p <= '9') {
			n = n * 10 + (*p - '0'); p++;
			if (n > 0x7fffffff) return 0;
		}
		if (p[0] != '/') return 0;
		*tid_out = n;
		after_pid = p + 1;
	} else {
		return 0;
	}

	/* A malformed task segment is left in the tail, where the
	 * caller's match fails. */
	if (after_pid[0] == 't' && after_pid[1] == 'a' &&
	    after_pid[2] == 's' && after_pid[3] == 'k' &&
	    after_pid[4] == '/') {
		const char *q = after_pid + 5;
		long m = 0;
		const char *p = q;
		while (*p >= '0' && *p <= '9') {
			m = m * 10 + (*p - '0'); p++;
			if (m > 0x7fffffff) return after_pid;
		}
		if (p == q || p[0] != '/') return after_pid;
		*tid_out = m;
		return p + 1;
	}
	return after_pid;
}

static const char *strip_proc_pid_prefix(const char *path, long *tid_out)
{
	*tid_out = -1;
	if (path[0] != '/' || path[1] != 'p' || path[2] != 'r' ||
	    path[3] != 'o' || path[4] != 'c' || path[5] != '/')
		return 0;
	return strip_pid_prefix_rel(path + 6, tid_out);
}

/* Does a strip_pid_prefix_rel tid name our process? */
static int resolve_mine(long tid)
{
	return tid < 0 ? 1 : is_my_tid(tid);
}

/* See proc_shadow.h. Ownership (a /proc/<n>/status read for a numeric
 * pid that isn't ours) is resolved only for a traversal or a reserved
 * fd number. */
size_t tawcroot_proc_magic_link_classify(const char *suf, int follow,
					 int *kind)
{
	*kind = TAWCROOT_PROC_MAGIC_NONE;
	long tid;
	const char *tail = strip_pid_prefix_rel(suf, &tid);
	if (!tail) return 0;
	const char *p;
	int is_fd = 0;
	if (tawc_starts_with(tail, "fd/")) {
		p = tail + 3;
		is_fd = 1;
	} else if (tawc_starts_with(tail, "map_files/")) {
		p = tail + 10;
	} else if (tawc_starts_with(tail, "cwd") &&
		   (tail[3] == 0 || tail[3] == '/')) {
		if (tail[3] || follow) *kind = TAWCROOT_PROC_MAGIC_CONTAIN;
		return (size_t)(tail + 3 - suf);
	} else if (tawc_starts_with(tail, "exe") &&
		   (tail[3] == 0 || tail[3] == '/')) {
		if ((tail[3] || follow) && resolve_mine(tid))
			*kind = TAWCROOT_PROC_MAGIC_EXE_OWN;
		return (size_t)(tail + 3 - suf);
	} else if (tawc_starts_with(tail, "root") &&
		   (tail[4] == 0 || tail[4] == '/')) {
		if (tail[4] || follow)
			*kind = resolve_mine(tid) ? TAWCROOT_PROC_MAGIC_ROOT_OWN
						  : TAWCROOT_PROC_MAGIC_CONTAIN;
		return (size_t)(tail + 4 - suf);
	} else {
		return 0;
	}
	const char *start = p;
	long n = 0;
	int numeric = 1;
	while (*p && *p != '/') {
		if (*p < '0' || *p > '9' || n > 0x7fffffff) numeric = 0;
		else n = n * 10 + (*p - '0');
		p++;
	}
	if (p == start) return 0;
	size_t ml = (size_t)(p - suf);
	/* Our reserved fds don't exist for the guest, whatever the mode. */
	if (is_fd && numeric && n <= 0x7fffffff &&
	    tawcroot_fd_is_reserved((int)n) &&
	    resolve_mine(tid)) {
		*kind = TAWCROOT_PROC_MAGIC_HIDDEN;
		return ml;
	}
	if (*p || follow)
		*kind = resolve_mine(tid) ? TAWCROOT_PROC_MAGIC_FD_OWN
					  : TAWCROOT_PROC_MAGIC_CONTAIN;
	return ml;
}


long tawcroot_compose_fd_relative(int dirfd, const char *gpath_str,
				char *out, size_t cap)
{
	if (dirfd < 0 || dirfd == AT_FDCWD) return TAWC_EINVAL;
	if (gpath_str[0] == '/') return TAWC_EINVAL;

	long n = tawcroot_proc_fd_to_host_path(dirfd, out, cap);
	if (n < 0) return n;
	size_t dl = (size_t)n;
	long e = 0;
	if (out[dl - 1] != '/') e = tawc_str_append(out, cap, &dl, "/");
	if (!e) e = tawc_str_append(out, cap, &dl, gpath_str);
	return e ? e : (long)dl;
}

int tawcroot_proc_link_classify(const char *path)
{
	long tid;
	const char *tail = strip_proc_pid_prefix(path, &tid);
	if (!tail) return TAWCROOT_PROC_LINK_NONE;
	if (tawc_streq(tail, "exe"))
		return resolve_mine(tid) ? TAWCROOT_PROC_LINK_EXE_SELF
					 : TAWCROOT_PROC_LINK_EXE_OTHER;
	/* Cross-process cwd links pass the kernel bytes through verbatim,
	 * like the rest of cross-process /proc — only ours synthesizes. */
	if (tawc_streq(tail, "cwd"))
		return resolve_mine(tid) ? TAWCROOT_PROC_LINK_CWD
					 : TAWCROOT_PROC_LINK_NONE;
	/* fd links: pid ownership is irrelevant (the readlink result is
	 * reverse-translated by prefix, equally correct for sibling
	 * tawcroot processes and a no-op for outside-view targets), so
	 * the status read is skipped entirely. */
	if (tail[0] == 'f' && tail[1] == 'd' && tail[2] == '/') {
		const char *p = tail + 3;
		if (*p < '0' || *p > '9') return TAWCROOT_PROC_LINK_NONE;
		while (*p >= '0' && *p <= '9') p++;
		if (*p == 0) return TAWCROOT_PROC_LINK_FD;
	}
	return TAWCROOT_PROC_LINK_NONE;
}

int tawcroot_is_proc_self_exe(const char *path)
{
	return tawcroot_proc_link_classify(path) == TAWCROOT_PROC_LINK_EXE_SELF;
}

int tawcroot_proc_self_fd_num(const char *path)
{
	long tid;
	const char *tail = strip_proc_pid_prefix(path, &tid);
	if (!tail || tail[0] != 'f' || tail[1] != 'd' || tail[2] != '/')
		return -1;
	const char *p = tail + 3;
	long n = 0;
	if (*p < '0' || *p > '9') return -1;
	while (*p >= '0' && *p <= '9') {
		n = n * 10 + (*p - '0'); p++;
		if (n > 0x7fffffff) return -1;
	}
	if (*p != 0 || !resolve_mine(tid)) return -1;
	return (int)n;
}

/* Classify a folded "proc/..." path (no leading '/'). */
static int shadow_classify_rel(const char *p)
{
	if (!tawc_starts_with(p, "proc/")) return TAWCROOT_PROC_SHADOW_NONE;
	p += 5;
	static const struct { const char *name; int kind; } files[] = {
		{ "sys/kernel/overflowuid", TAWCROOT_PROC_SHADOW_OVERFLOWUID },
		{ "sys/kernel/overflowgid", TAWCROOT_PROC_SHADOW_OVERFLOWGID },
		/* Only the file: the directory and per-bus subdirs keep the
		 * kernel's EACCES. */
		{ "bus/pci/devices",        TAWCROOT_PROC_SHADOW_PCI_DEVICES },
		{ "stat",                   TAWCROOT_PROC_SHADOW_STAT },
		{ "version",                TAWCROOT_PROC_SHADOW_VERSION },
		{ "uptime",                 TAWCROOT_PROC_SHADOW_UPTIME },
		{ "loadavg",                TAWCROOT_PROC_SHADOW_LOADAVG },
		/* SysV IPC is the broker's, not the kernel's (ipc.h). */
		{ "sysvipc/msg",            TAWCROOT_PROC_SHADOW_SYSVIPC_MSG },
		{ "sysvipc/sem",            TAWCROOT_PROC_SHADOW_SYSVIPC_SEM },
		{ "sysvipc/shm",            TAWCROOT_PROC_SHADOW_SYSVIPC_SHM },
		{ "sys/kernel/msgmax",      TAWCROOT_PROC_SHADOW_MSGMAX },
		{ "sys/kernel/msgmnb",      TAWCROOT_PROC_SHADOW_MSGMNB },
		{ "sys/kernel/msgmni",      TAWCROOT_PROC_SHADOW_MSGMNI },
		{ "sys/kernel/sem",         TAWCROOT_PROC_SHADOW_SEM },
		{ "sys/kernel/shmmax",      TAWCROOT_PROC_SHADOW_SHMMAX },
		{ "sys/kernel/shmall",      TAWCROOT_PROC_SHADOW_SHMALL },
		{ "sys/kernel/shmmni",      TAWCROOT_PROC_SHADOW_SHMMNI },
	};
	for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
		if (tawc_streq(p, files[i].name)) return files[i].kind;
	/* Last: the only kind that can cost a /proc/<n>/status read. */
	long tid;
	const char *tail = strip_pid_prefix_rel(p, &tid);
	if (tail && tawc_streq(tail, "maps") && resolve_mine(tid))
		return TAWCROOT_PROC_SHADOW_MAPS;
	return TAWCROOT_PROC_SHADOW_NONE;
}

/* The one classifier behind all four surfaces. `//`, `.` and `..`
 * spellings are folded, so /proc/./stat can't reach the denied inode;
 * a trailing '/' or '/.' asks for a directory and never matches a
 * shadowed file. The fold is lexical, so `..` after a magic link
 * (/proc/self/cwd/../maps) can match wrongly. */
int tawcroot_proc_shadow_classify(const char *path)
{
	if (!tawc_starts_with(path, "/proc/"))
		return TAWCROOT_PROC_SHADOW_NONE;
	int fold = 0;
	size_t n = 0;
	for (; path[n]; n++)
		if (path[n] == '/' && (path[n + 1] == '/' || path[n + 1] == '.'))
			fold = 1;
	if (!fold) return shadow_classify_rel(path + 1);
	if (path[n - 1] == '/' || (path[n - 1] == '.' && path[n - 2] == '/'))
		return TAWCROOT_PROC_SHADOW_NONE;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	if (tawcroot_path_fold_absolute(path, scratch->buf[0],
					TAWCROOT_PATH_SCRATCH_SIZE) < 0)
		return TAWCROOT_PROC_SHADOW_NONE;
	return shadow_classify_rel(scratch->buf[0]);
}

/* Find the start of the path field in a maps line.
 *
 * Format: addr-range perms offset dev inode <whitespace>path
 * Path may be empty, a real path starting with '/', a `[bracketed]`
 * marker, or `(deleted)` etc. The kernel's show_map_vma escapes only
 * '\n' inside the path (as '\012'); spaces appear literally — the
 * '\040' space-escaping is /proc/mounts, not maps. Once we've crossed
 * the inode/whitespace boundary, everything until '\n' is the path
 * field.
 *
 * Returns the byte offset within `line[0..len)` of the first byte of
 * the path field, or `len` if no path is present (line is shorter
 * than the 5 mandatory fields).
 *
 * Strategy: walk to the end of the inode field (5th run of
 * non-whitespace tokens), then skip whitespace.
 */
static size_t find_path_offset(const char *line, size_t len)
{
	size_t i = 0;
	int    fields = 0;
	while (i < len && line[i] != '\n') {
		/* skip leading whitespace */
		while (i < len && line[i] != '\n' &&
		       (line[i] == ' ' || line[i] == '\t')) i++;
		if (i >= len || line[i] == '\n') break;
		/* if we already have 5 fields, the next token IS the path */
		if (fields == 5) return i;
		/* consume one non-whitespace token */
		while (i < len && line[i] != '\n' &&
		       line[i] != ' ' && line[i] != '\t') i++;
		fields++;
	}
	return i;  /* end-of-line: no path field */
}

/* The kernel appends exactly one tag to a maps path: " (deleted)" for
 * unlinked files (fs/proc/task_mmu.c show_map_vma). Split it off by
 * matching that literal suffix; any other " (" sequence is part of the
 * path itself. A file whose real name ends in " (deleted)" is
 * indistinguishable from the kernel tag — we split it anyway, same as
 * every other maps consumer. Returns the path length with the tag (if
 * present) excluded. */
static size_t split_deleted_tag(const char *path, size_t len)
{
	static const char tag[]   = " (deleted)";
	const size_t      tag_len = sizeof tag - 1;
	if (len >= tag_len &&
	    memcmp(path + len - tag_len, tag, tag_len) == 0)
		return len - tag_len;
	return len;
}

/* Write `n` bytes; returns -ENOSPC if buffer would overflow. */
static long out_write(char *out, size_t out_cap, size_t *off,
		      const char *src, size_t n)
{
	if (*off + n > out_cap) return TAWC_ENOSPC;
	for (size_t i = 0; i < n; i++) out[*off + i] = src[i];
	*off += n;
	return 0;
}

long tawcroot_proc_maps_rewrite(const char *in, size_t in_len,
				char *out, size_t out_cap)
{
	if (!in || !out) return TAWC_ENOSPC;

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *xlated = scratch->buf[0];

	size_t out_off = 0;
	size_t i       = 0;
	while (i < in_len) {
		/* find end of this line (inclusive of '\n' if present) */
		size_t line_end = i;
		while (line_end < in_len && in[line_end] != '\n') line_end++;
		int has_nl = (line_end < in_len);
		size_t line_len = line_end - i;
		const char *line = in + i;

		size_t path_off = find_path_offset(line, line_len);
		size_t path_len = line_len - path_off;

		/* Decide whether to attempt rewrite:
		 *   - empty path → emit verbatim
		 *   - starts with '[' → bracketed pseudo-path, emit verbatim
		 *   - starts with '/' → real path, try reverse-translate
		 *   - anything else → emit verbatim (defensive) */
		const char *p = line + path_off;
		int do_rewrite = (path_len > 0 && p[0] == '/');

		/* Emit prefix (everything up to the path field) verbatim. */
		long e = out_write(out, out_cap, &out_off, line, path_off);
		if (e < 0) return e;

		if (do_rewrite) {
			/* Reverse-translate only the path proper; the kernel
			 * " (deleted)" tag, if any, is re-attached verbatim. */
			size_t plen = split_deleted_tag(p, path_len);

			long rl = tawcroot_host_path_to_guest_abs(
				p, plen, xlated, TAWCROOT_PATH_SCRATCH_SIZE);
			if (rl > 0) {
				e = out_write(out, out_cap, &out_off,
					      xlated, (size_t)rl);
				if (e < 0) return e;
				/* trailing tag (e.g. " (deleted)") + rest */
				e = out_write(out, out_cap, &out_off,
					      p + plen, path_len - plen);
				if (e < 0) return e;
			} else {
				/* No prefix matched — emit the path verbatim. */
				e = out_write(out, out_cap, &out_off,
					      p, path_len);
				if (e < 0) return e;
			}
		} else {
			e = out_write(out, out_cap, &out_off, p, path_len);
			if (e < 0) return e;
		}

		if (has_nl) {
			e = out_write(out, out_cap, &out_off, "\n", 1);
			if (e < 0) return e;
			i = line_end + 1;
		} else {
			i = line_end;
		}
	}
	return (long)out_off;
}

/* /proc/self/maps shadow: read the kernel's file in full, rewrite each
 * path, hand back a memfd. Both buffers are anonymous mmaps that grow
 * by doubling from 1 MiB (one allocation for most processes, little
 * self-perturbation of the maps being read; a Firefox-scale process
 * needs more). */
#define MAPS_BUF_SIZE  ((size_t)1 << 20)
/* Hard ceiling so a runaway never exhausts address space; 256 MiB is
 * orders of magnitude past any real /proc/self/maps. */
#define MAPS_BUF_MAX   ((size_t)256 << 20)

static long maps_mmap(size_t cap)
{
	long r = tawc_mmap(0, cap, TAWC_MM_PROT_READ | TAWC_MM_PROT_WRITE,
			   TAWC_MM_MAP_PRIVATE | TAWC_MM_MAP_ANON, -1, 0);
	if (r < 0 && r > -4096) return r;
	if (r == 0) return TAWC_ENOMEM;
	return r;
}

/* Read the whole of an already-open fd into a growable anonymous
 * mapping. On success sets the region and cap out-params to the mapping
 * and returns the byte length; on failure unmaps and returns -errno. */
static long read_all_growable(int fd, long *region, size_t *cap)
{
	size_t c = MAPS_BUF_SIZE;
	long reg = maps_mmap(c);
	if (reg < 0) return reg;
	char *buf = (char *)(uintptr_t)reg;
	size_t len = 0;
	for (;;) {
		if (len == c) {
			if (c >= MAPS_BUF_MAX) break;  /* ceiling: stop reading */
			size_t nc = c * 2;
			long nreg = maps_mmap(nc);
			if (nreg < 0) {
				(void)tawc_munmap((void *)(uintptr_t)reg, c);
				return nreg;
			}
			char *nbuf = (char *)(uintptr_t)nreg;
			for (size_t k = 0; k < len; k++) nbuf[k] = buf[k];
			(void)tawc_munmap((void *)(uintptr_t)reg, c);
			reg = nreg; buf = nbuf; c = nc;
		}
		long n = tawc_read(fd, buf + len, c - len);
		if (n == 0) break;
		if (n < 0) {
			(void)tawc_munmap((void *)(uintptr_t)reg, c);
			return n;
		}
		len += (size_t)n;
	}
	*region = reg;
	*cap = c;
	return (long)len;
}

/* Create a CLOEXEC memfd preloaded with `len` bytes and rewound to
 * offset 0. Returns the fd or -errno. */
static long memfd_from_bytes(const char *name, const char *bytes, size_t len)
{
	long memfd = tawc_memfd_create(name, 1U /*MFD_CLOEXEC*/);
	if (memfd < 0) return memfd;
	size_t written = 0;
	while (written < len) {
		long w = tawc_write((int)memfd, bytes + written,
				    len - written);
		if (w <= 0) {
			tawc_close((int)memfd);
			return w < 0 ? w : TAWC_EFAULT;
		}
		written += (size_t)w;
	}
	long sk = tawc_lseek((int)memfd, 0, 0 /*SEEK_SET*/);
	if (sk < 0) {
		tawc_close((int)memfd);
		return sk;
	}
	return memfd;
}

static long open_proc_maps_shadow(void)
{
	long src = tawc_openat(AT_FDCWD, "/proc/self/maps",
			       O_RDONLY | O_CLOEXEC, 0);
	if (src < 0) return src;

	long in_region;
	size_t in_cap;
	long in_len = read_all_growable((int)src, &in_region, &in_cap);
	tawc_close((int)src);
	if (in_len < 0) return in_len;
	char *in_buf = (char *)(uintptr_t)in_region;

	/* Output: reverse-translation can lengthen lines (a bind dst
	 * longer than its src), so size above the input by half again plus
	 * a megabyte and grow-retry on ENOSPC. */
	size_t out_cap = (size_t)in_len + (size_t)in_len / 2 + MAPS_BUF_SIZE;
	long out_region = maps_mmap(out_cap);
	if (out_region < 0) {
		(void)tawc_munmap((void *)(uintptr_t)in_region, in_cap);
		return out_region;
	}
	long out_len;
	for (;;) {
		out_len = tawcroot_proc_maps_rewrite(
			in_buf, (size_t)in_len,
			(char *)(uintptr_t)out_region, out_cap);
		if (out_len != TAWC_ENOSPC) break;
		if (out_cap >= MAPS_BUF_MAX) break;  /* ceiling */
		(void)tawc_munmap((void *)(uintptr_t)out_region, out_cap);
		out_cap *= 2;
		out_region = maps_mmap(out_cap);
		if (out_region < 0) {
			(void)tawc_munmap((void *)(uintptr_t)in_region, in_cap);
			return out_region;
		}
	}
	(void)tawc_munmap((void *)(uintptr_t)in_region, in_cap);
	if (out_len < 0) {
		(void)tawc_munmap((void *)(uintptr_t)out_region, out_cap);
		return out_len;
	}
	long memfd = memfd_from_bytes("tawcroot-maps",
				      (const char *)(uintptr_t)out_region,
				      (size_t)out_len);
	(void)tawc_munmap((void *)(uintptr_t)out_region, out_cap);
	return memfd;
}

/* /proc/sys/kernel/overflow{uid,gid}: the kernel default "65534\n".
 * SELinux denies the real files; bwrap reads both before unshare and
 * must get far enough to fail the way glycin's sandbox autodetect
 * recognizes. The memfd name tells the two apart in fd readlinks. */
static long open_proc_overflow_id_shadow(const char *memfd_name)
{
	return memfd_from_bytes(memfd_name, "65534\n", 6);
}

/* /proc/bus/pci/devices: empty, the "no PCI devices" state libpci
 * handles. The real file's EACCES makes libpci exit(1), killing
 * Firefox's glxtest probe (notes/firefox.md "libpci probe"). */
static long open_proc_bus_pci_devices_shadow(void)
{
	return tawc_memfd_create("tawcroot-pci-devices",
				 1U /*MFD_CLOEXEC*/);
}

static void realtime_now(long *sec, long *nsec)
{
	struct { long sec; long nsec; } rt = { 0, 0 };
	(void)TAWC_RAW(TAWC_SYS_clock_gettime, 0 /*CLOCK_REALTIME*/,
		       (long)&rt, 0, 0, 0, 0);
	*sec = rt.sec;
	*nsec = rt.nsec;
}

/* CLOCK_BOOTTIME as (seconds, centiseconds). Both /proc/uptime fields
 * and the /proc/stat idle line derive from this one helper — they have
 * to agree or procps computes a negative CPU usage. */
static void boottime_now(long *sec, long *cs)
{
	struct { long sec; long nsec; } bt = { 0, 0 };
	(void)TAWC_RAW(TAWC_SYS_clock_gettime, 7 /*CLOCK_BOOTTIME*/,
		       (long)&bt, 0, 0, 0, 0);
	if (bt.sec < 0) bt.sec = 0;
	*sec = bt.sec;
	*cs  = bt.nsec / 10000000;
}

static long open_proc_stat_shadow(void)
{
	long rt_sec, rt_nsec, up_sec, up_cs;
	realtime_now(&rt_sec, &rt_nsec);
	boottime_now(&up_sec, &up_cs);
	long btime = rt_sec - up_sec;
	if (btime < 1) btime = 1;
	/* USER_HZ is 100 on both supported arches. */
	long idle_ticks = up_sec * 100;

	char buf[256];
	size_t pos = 0;
	long e = 0;
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "cpu  0 0 0 ");
	if (!e) e = tawc_str_append_dec(buf, sizeof buf, &pos, idle_ticks);
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos,
	                            " 0 0 0 0 0 0\nintr 0\nctxt 0\nbtime ");
	if (!e) e = tawc_str_append_dec(buf, sizeof buf, &pos, btime);
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos,
	                            "\nprocesses 1\nprocs_running 1\n"
	                            "procs_blocked 0\n");
	if (e) return TAWC_EFAULT;
	return memfd_from_bytes("tawcroot-stat", buf, pos);
}

/* Append "<sec>.<cs>" with the centiseconds zero-padded to two digits,
 * the fixed shape every /proc/uptime parser expects. */
static long append_secs_cs(char *buf, size_t cap, size_t *pos,
			   long sec, long cs)
{
	long e = tawc_str_append_dec(buf, cap, pos, sec);
	if (!e) e = tawc_str_append(buf, cap, pos, cs < 10 ? ".0" : ".");
	if (!e) e = tawc_str_append_dec(buf, cap, pos, cs);
	return e;
}

/* /proc/version shadow fd. Android labels the real file
 * `u:object_r:proc_version:s0`, which untrusted_app may neither read
 * nor getattr, and the denial is dontaudit'ed so logcat shows nothing.
 * LibreOffice's `oosplash` stats it once and hard-exits with
 * "ERROR: /proc not mounted" when that fails, so a plain `libreoffice
 * --version` never starts. uname(2) is unaffected, so the real kernel
 * strings are available: the synthesized file has the kernel's own
 * shape — release, builder parenthetical, compiler parenthetical,
 * version — with only the two parentheticals invented.
 * `tawcroot@android` doubles as the marker the hosted tests grep for,
 * since a test host's real /proc/version IS readable and would
 * otherwise be indistinguishable from a passthrough. */
static long open_proc_version_shadow(void)
{
	/* Linux's `new_utsname`: six __NEW_UTS_LEN+1 == 65-byte fields. */
	struct { char f[6][65]; } uts;
	memset(&uts, 0, sizeof uts);
	if (TAWC_RAW(TAWC_SYS_uname, (long)&uts, 0, 0, 0, 0, 0) < 0)
		return TAWC_EIO;
	uts.f[2][64] = 0;
	uts.f[3][64] = 0;

	char buf[320];
	size_t pos = 0;
	long e = tawc_str_append(buf, sizeof buf, &pos, "Linux version ");
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, uts.f[2]);
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos,
				    " (tawcroot@android) (tawcroot) ");
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, uts.f[3]);
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "\n");
	if (e) return TAWC_EFAULT;
	return memfd_from_bytes("tawcroot-version", buf, pos);
}

/* /proc/uptime shadow fd. Also denied to untrusted_app; `uptime`, `w`
 * and procps in general want it. Idle is reported EQUAL to uptime,
 * matching the all-ticks-idle cpu line the /proc/stat shadow derives
 * from the same boottime_now(). */
static long open_proc_uptime_shadow(void)
{
	long sec, cs;
	boottime_now(&sec, &cs);

	char buf[96];
	size_t pos = 0;
	long e = append_secs_cs(buf, sizeof buf, &pos, sec, cs);
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, " ");
	if (!e) e = append_secs_cs(buf, sizeof buf, &pos, sec, cs);
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "\n");
	if (e) return TAWC_EFAULT;
	return memfd_from_bytes("tawcroot-uptime", buf, pos);
}

/* /proc/loadavg shadow fd. Fixed zero loads (we cannot see the host
 * scheduler), one runnable of one, and our own pid as "last pid" —
 * every consumer treats that field as informational. */
static long open_proc_loadavg_shadow(void)
{
	char buf[96];
	size_t pos = 0;
	long e = tawc_str_append(buf, sizeof buf, &pos, "0.00 0.00 0.00 1/1 ");
	if (!e) e = tawc_str_append_dec(buf, sizeof buf, &pos,
					TAWC_RAW(TAWC_SYS_getpid,
						 0, 0, 0, 0, 0, 0));
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "\n");
	if (e) return TAWC_EFAULT;
	return memfd_from_bytes("tawcroot-loadavg", buf, pos);
}

/* /proc/sysvipc/<kind>: the broker's table, in the kernel's layout. */
static long open_sysvipc_shadow(long kind)
{
	size_t cap = IPC_MAX_PAYLOAD;
	long p = tawc_mmap(0, cap, 3, 0x22, -1, 0);
	if (p < 0 && p > -4096) return TAWC_ENOMEM;
	const int64_t a[6] = { kind, 0, 0, 0, 0, 0 };
	struct ipc_rep rep;
	long rv = tawcroot_ipc_call(IPC_OP_PROC_LIST, a, 0, 0, (void *)p, cap,
				    &rep, 0);
	long fd = rv < 0 ? rv
		: memfd_from_bytes("tawcroot-sysvipc", (const char *)p,
				   rep.data_len < cap ? rep.data_len : cap);
	tawc_munmap((void *)p, cap);
	return fd;
}

/* The IPC limits sysctls (read-only here: the broker's are fixed). */
static long open_ipc_limit_shadow(int kind)
{
	char buf[96];
	size_t pos = 0;
	long e = 0;
	switch (kind) {
	case TAWCROOT_PROC_SHADOW_MSGMAX:
		e = tawc_str_append_dec(buf, sizeof buf, &pos, IPC_MSGMAX); break;
	case TAWCROOT_PROC_SHADOW_MSGMNB:
		e = tawc_str_append_dec(buf, sizeof buf, &pos, IPC_MSGMNB); break;
	case TAWCROOT_PROC_SHADOW_MSGMNI:
	case TAWCROOT_PROC_SHADOW_SHMMNI:
		e = tawc_str_append_dec(buf, sizeof buf, &pos,
					kind == TAWCROOT_PROC_SHADOW_MSGMNI
					? IPC_MSGMNI : IPC_SHMMNI);
		break;
	case TAWCROOT_PROC_SHADOW_SEM:
		/* SEMMSL SEMMNS SEMOPM SEMMNI, tab-separated. */
		e = tawc_str_append_dec(buf, sizeof buf, &pos, IPC_SEMMSL);
		if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "\t");
		if (!e) e = tawc_str_append_dec(buf, sizeof buf, &pos,
						(long)IPC_SEMMNS);
		if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "\t");
		if (!e) e = tawc_str_append_dec(buf, sizeof buf, &pos,
						IPC_SEMOPM);
		if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "\t");
		if (!e) e = tawc_str_append_dec(buf, sizeof buf, &pos,
						IPC_SEMMNI);
		break;
	case TAWCROOT_PROC_SHADOW_SHMMAX:
	case TAWCROOT_PROC_SHADOW_SHMALL:
		e = tawc_str_append_dec(buf, sizeof buf, &pos,
					(long)IPC_SHMMAX);
		break;
	}
	if (!e) e = tawc_str_append(buf, sizeof buf, &pos, "\n");
	if (e) return TAWC_EFAULT;
	return memfd_from_bytes("tawcroot-ipc-limit", buf, pos);
}

long tawcroot_proc_shadow_open(int kind)
{
	switch (kind) {
	case TAWCROOT_PROC_SHADOW_SYSVIPC_MSG:
	case TAWCROOT_PROC_SHADOW_SYSVIPC_SEM:
	case TAWCROOT_PROC_SHADOW_SYSVIPC_SHM:
		return open_sysvipc_shadow(kind - TAWCROOT_PROC_SHADOW_SYSVIPC_MSG);
	case TAWCROOT_PROC_SHADOW_MSGMAX:
	case TAWCROOT_PROC_SHADOW_MSGMNB:
	case TAWCROOT_PROC_SHADOW_MSGMNI:
	case TAWCROOT_PROC_SHADOW_SEM:
	case TAWCROOT_PROC_SHADOW_SHMMAX:
	case TAWCROOT_PROC_SHADOW_SHMALL:
	case TAWCROOT_PROC_SHADOW_SHMMNI:
		return open_ipc_limit_shadow(kind);
	case TAWCROOT_PROC_SHADOW_MAPS:
		return open_proc_maps_shadow();
	case TAWCROOT_PROC_SHADOW_OVERFLOWUID:
		return open_proc_overflow_id_shadow("tawcroot-overflowuid");
	case TAWCROOT_PROC_SHADOW_OVERFLOWGID:
		return open_proc_overflow_id_shadow("tawcroot-overflowgid");
	case TAWCROOT_PROC_SHADOW_PCI_DEVICES:
		return open_proc_bus_pci_devices_shadow();
	case TAWCROOT_PROC_SHADOW_STAT:
		return open_proc_stat_shadow();
	case TAWCROOT_PROC_SHADOW_VERSION:
		return open_proc_version_shadow();
	case TAWCROOT_PROC_SHADOW_UPTIME:
		return open_proc_uptime_shadow();
	case TAWCROOT_PROC_SHADOW_LOADAVG:
		return open_proc_loadavg_shadow();
	default:
		return TAWC_EINVAL;
	}
}

/* ---- metadata surfaces ------------------------------------------------
 *
 * Deliberately NOT "build the memfd and fstat it": for MAPS that would
 * read and rewrite the whole maps file on every stat, and an `ls -l
 * /proc/self` stats a lot. A procfs regular-file inode is fully
 * describable without its content — mode, one link, root-owned, size 0,
 * "now" for all three times — so synthesize the numbers directly.
 */

/* Device of the procfs mount. /proc itself is readable and statable
 * (Android's denials are per-file labels, not the mount), so one probe
 * serves the process lifetime; racing probers all store the same value.
 * Nothing in the target workloads compares st_dev, but keeping the
 * shadows on the procfs device costs one syscall total. */
static unsigned int proc_dev_major_cache, proc_dev_minor_cache;
static int proc_dev_known;

static void proc_dev_probe(void)
{
	if (proc_dev_known) return;
	struct statx sx;
	memset(&sx, 0, sizeof sx);
	if (tawc_statx(AT_FDCWD, "/proc", 0, STATX_INO, &sx) != 0)
		return;
	proc_dev_major_cache = sx.stx_dev_major;
	proc_dev_minor_cache = sx.stx_dev_minor;
	proc_dev_known = 1;
}

/* A fixed per-kind inode, parked far above any real procfs number so it
 * can't collide with one the guest saw through a passthrough stat. */
static unsigned long shadow_ino(int kind)
{
	return 0x7a77c0000000UL + (unsigned long)kind;
}

long tawcroot_proc_shadow_stat(int kind, struct stat *out)
{
	if (kind <= TAWCROOT_PROC_SHADOW_NONE ||
	    kind > TAWCROOT_PROC_SHADOW_KIND_MAX)
		return TAWC_EINVAL;
	proc_dev_probe();
	long sec, nsec;
	realtime_now(&sec, &nsec);

	memset(out, 0, sizeof *out);
	out->st_dev = (__typeof__(out->st_dev))
		TAWC_MKDEV(proc_dev_major_cache, proc_dev_minor_cache);
	out->st_ino = (__typeof__(out->st_ino))shadow_ino(kind);
	out->st_mode = S_IFREG | 0444;
	out->st_nlink = 1;
	out->st_blksize = 1024;
	out->st_atim.tv_sec = sec; out->st_atim.tv_nsec = nsec;
	out->st_mtim.tv_sec = sec; out->st_mtim.tv_nsec = nsec;
	out->st_ctim.tv_sec = sec; out->st_ctim.tv_nsec = nsec;
	return 0;
}

long tawcroot_proc_shadow_statx(int kind, unsigned int mask,
				struct statx *out)
{
	struct stat st;
	long e = tawcroot_proc_shadow_stat(kind, &st);
	if (e) return e;
	tawcroot_stat_to_statx(&st, out);
	/* Mount id: no backing fd for the synthetic file, but it claims to
	 * live on the procfs mount, so an O_PATH fd of /proc answers for
	 * it. Same reason the shm synthesizers fill one — systemd's
	 * chase() EUNATCHes without it. */
	if (mask & (STATX_MNT_ID | STATX_MNT_ID_UNIQUE)) {
		long pfd = tawc_openat(AT_FDCWD, "/proc",
				       O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
		if (pfd >= 0) {
			tawcroot_statx_fill_mnt_id((int)pfd, 0, mask, out);
			tawc_close((int)pfd);
		}
	}
	return 0;
}

long tawcroot_proc_shadow_access(int kind, int mode)
{
	if (kind <= TAWCROOT_PROC_SHADOW_NONE ||
	    kind > TAWCROOT_PROC_SHADOW_KIND_MAX)
		return TAWC_EINVAL;
	/* The shadows are 0444 regular files: F_OK and R_OK pass, any
	 * write or execute probe is -EACCES. faccessat carries no flags
	 * and faccessat2-with-flags is already -ENOSYS'd by the handler,
	 * so there is no NOFOLLOW variant to consider. */
	if (mode & (2 /*W_OK*/ | 1 /*X_OK*/)) return TAWC_EACCES;
	return 0;
}
