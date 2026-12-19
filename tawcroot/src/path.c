/* Path translation: the current root view (rootfs fd + host path,
 * binds), host→guest reverse translation, and tawcroot_path_translate
 * (one tawcroot_path_walk plus the /proc magic-link policy). No
 * allocation, no libc, async-signal-safe; PATH_MAX buffers come from
 * path_scratch. See notes/tawcroot/path-translation.md. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_walk.h"
#include "path_scratch.h"
#include "proc_shadow.h"
#include "raw_sys.h"
#include "rescue.h"
#include "seqlock.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

int    tawcroot_rootfs_fd               = -1;
int    tawcroot_root_ro                 = 0;
char   tawcroot_rootfs_host_path[4096]  = {0};
size_t tawcroot_rootfs_host_path_len    = 0;

char   tawcroot_guest_exe_path[4096]    = {0};
size_t tawcroot_guest_exe_path_len      = 0;

char   tawcroot_self_host_path[4096]    = {0};
size_t tawcroot_self_host_path_len      = 0;

void tawcroot_set_guest_exe_path(const char *path)
{
	char  *exe = tawcroot_guest_exe_path;
	size_t cap = sizeof tawcroot_guest_exe_path;
	long   n   = -1;
	exe[0] = 0;
	/* What the kernel would report under a real chroot: the canonical
	 * path, symlinks resolved. $ORIGIN RPATHs depend on it (firefox
	 * launched as /usr/sbin/firefox must see /usr/lib/firefox). */
	if (path && tawcroot_rootfs_fd >= 0) {
		TAWCROOT_PATH_SCRATCH_AUTO(scratch);
		char *suffix = scratch->buf[0];
		tawcroot_path_result r = tawcroot_path_translate(
			path, suffix, TAWCROOT_PATH_SCRATCH_SIZE,
			TAWCROOT_PATH_FOLLOW, TAWCROOT_PATH_INTENT_READ);
		long fd = r.err ? r.err
			: tawc_openat(r.base_fd, suffix[0] ? suffix : ".",
				      O_PATH | O_CLOEXEC, 0);
		if (fd >= 0) {
			n = tawcroot_fd_to_guest_abs((int)fd, exe, cap);
			tawc_close((int)fd);
		}
		/* Missing target: the walked rootfs path is still canonical. */
		size_t pos = 0;
		if (n < 0 && r.err == 0 && r.base_fd == tawcroot_rootfs_fd &&
		    !tawc_str_append(exe, cap, &pos, "/") &&
		    !tawc_str_append(exe, cap, &pos, suffix))
			n = (long)pos;
	}
	if (n < 0 && path) n = tawc_str_copy(exe, cap, path);
	tawcroot_guest_exe_path_len = n < 0 ? 0 : (size_t)n;
	if (n < 0) exe[0] = 0;
}

void tawcroot_set_guest_exe(int fd, const char *path)
{
	struct stat st;
	long n = -1;
	if (TAWC_RAW(TAWC_SYS_fstat, fd, (long)&st, 0, 0, 0, 0) == 0 &&
	    st.st_nlink > 0)
		n = tawcroot_fd_to_guest_abs(fd, tawcroot_guest_exe_path,
					     sizeof tawcroot_guest_exe_path);
	if (n > 0)
		tawcroot_guest_exe_path_len = (size_t)n;
	else
		tawcroot_set_guest_exe_path(path);
}

void tawcroot_init_self_host_path(void)
{
	long n = tawc_readlinkat(AT_FDCWD, "/proc/self/exe",
				 tawcroot_self_host_path,
				 sizeof tawcroot_self_host_path - 1);
	/* Exact-fit means possibly truncated; a truncated path would
	 * false-match prefixes in the /proc/self/exe substitution, so
	 * treat it like failure (substitution just never fires). */
	if (n < 0 || (size_t)n >= sizeof tawcroot_self_host_path - 1) {
		tawcroot_self_host_path[0]   = 0;
		tawcroot_self_host_path_len  = 0;
		return;
	}
	tawcroot_self_host_path[n]   = 0;
	tawcroot_self_host_path_len  = (size_t)n;
}

struct tawcroot_bind tawcroot_binds[TAWCROOT_MAX_BINDS];
size_t               tawcroot_n_binds = 0;

long tawcroot_proc_fd_to_host_path(int fd, char *out, size_t out_cap)
{
	if (!out || out_cap < 2) return TAWC_EINVAL;

	char link[64];
	if (tawc_proc_fd_path(link, sizeof link, fd, 0) < 0)
		return TAWC_EINVAL;

	long n = tawc_readlinkat(AT_FDCWD, link, out, out_cap - 1);
	if (n < 0) return n;
	if ((size_t)n >= out_cap - 1) return TAWC_ENAMETOOLONG;
	/* Empty or relative: /proc is not mounted. */
	if (n == 0 || out[0] != '/') return TAWC_EINVAL;
	while (n > 1 && out[n - 1] == '/') n--;
	out[n] = 0;
	return n;
}

/* Longest-prefix owner of host[0..n): the rootfs (*bind = NULL) or an
 * active bind src. Ties go to the rootfs, then to the earlier bind.
 * Returns the matched prefix length, 0 when outside the view. */
static size_t view_match(const char *host, size_t n,
			 const struct tawcroot_bind **bind)
{
	*bind = 0;
	size_t best = 0;
	if (tawcroot_host_path_under(host, n, tawcroot_rootfs_host_path,
				     tawcroot_rootfs_host_path_len))
		best = tawcroot_rootfs_host_path_len;
	for (size_t i = 0; i < tawcroot_n_binds; i++) {
		const struct tawcroot_bind *b = &tawcroot_binds[i];
		if (b->active && b->src_len > best &&
		    tawcroot_host_path_under(host, n, b->src, b->src_len)) {
			*bind = b;
			best = b->src_len;
		}
	}
	return best;
}

/* Root-view sequence, even = stable. chroot swaps the view (rootfs fd
 * and host path, RO bit, bind table, memo) inside a write section; the
 * view-reading entry points below retry a pass that raced it, so no
 * thread acts on a mix of two views.
 *
 * Fork repair, as in seqlock.h: the writer counts itself in
 * tawc_seq_writers (wiped on fork) and, before touching the view,
 * backs it up and marks `g_view_backed`. A fork child that finds the
 * sequence odd with no writer counted rolls the view back from the
 * backup (or, unmarked, finds it untouched) and ends the write: the
 * child sees the view from before the chroot, as if it forked first. */
static uint32_t g_view_seq;
static uint32_t g_view_backed;  /* odd seq whose old view g_view_bak holds */
static struct {
	int         rootfs_fd, root_ro;
	size_t      host_len, n_binds;
	char        host[sizeof tawcroot_rootfs_host_path];
	struct tawcroot_bind binds[TAWCROOT_MAX_BINDS];
	const void *memo;
	size_t      exe_len;
	char        exe[sizeof tawcroot_guest_exe_path];
} g_view_bak;

static void view_repair(void)
{
	uint32_t s = __atomic_load_n(&g_view_seq, __ATOMIC_SEQ_CST);
	if (!(s & 1) || __atomic_load_n(tawc_seq_writers, __ATOMIC_SEQ_CST))
		return;
	/* Odd and uncounted: inherited. Claimed at s + 2, like a writer. */
	__atomic_fetch_add(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
	if (__atomic_compare_exchange_n(&g_view_seq, &s, s + 2, 0,
					__ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
		if (__atomic_load_n(&g_view_backed, __ATOMIC_ACQUIRE) == s) {
			tawcroot_rootfs_fd = g_view_bak.rootfs_fd;
			tawcroot_root_ro   = g_view_bak.root_ro;
			tawcroot_rootfs_host_path_len = g_view_bak.host_len;
			memcpy(tawcroot_rootfs_host_path, g_view_bak.host,
			       sizeof g_view_bak.host);
			tawcroot_n_binds = g_view_bak.n_binds;
			memcpy(tawcroot_binds, g_view_bak.binds,
			       sizeof g_view_bak.binds);
			tawcroot_path_memo_restore(g_view_bak.memo);
			tawcroot_guest_exe_path_len = g_view_bak.exe_len;
			memcpy(tawcroot_guest_exe_path, g_view_bak.exe,
			       sizeof g_view_bak.exe);
		}
		__atomic_store_n(&g_view_seq, s + 3, __ATOMIC_SEQ_CST);
	}
	__atomic_fetch_sub(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
}

static uint32_t view_read_begin(void)
{
	for (unsigned spins = 0;;) {
		uint32_t s = __atomic_load_n(&g_view_seq, __ATOMIC_ACQUIRE);
		if (!(s & 1)) return s;
		if (++spins % TAWC_SEQ_REPAIR_SPINS == 0) view_repair();
	}
}

static int view_read_retry(uint32_t s)
{
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	return __atomic_load_n(&g_view_seq, __ATOMIC_RELAXED) != s;
}

static uint32_t g_view_write_s;

void tawcroot_view_write_begin(void)
{
	for (unsigned spins = 0;;) {
		uint32_t s = __atomic_load_n(&g_view_seq, __ATOMIC_RELAXED);
		if (s & 1) {
			if (++spins % TAWC_SEQ_REPAIR_SPINS == 0) view_repair();
			continue;
		}
		/* Counted before odd, uncounted after even (seqlock.h). */
		__atomic_fetch_add(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
		if (__atomic_compare_exchange_n(&g_view_seq, &s, s + 1, 0,
						__ATOMIC_SEQ_CST,
						__ATOMIC_RELAXED)) {
			g_view_write_s = s;
			break;
		}
		__atomic_fetch_sub(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
	}
	g_view_bak.rootfs_fd = tawcroot_rootfs_fd;
	g_view_bak.root_ro   = tawcroot_root_ro;
	g_view_bak.host_len  = tawcroot_rootfs_host_path_len;
	memcpy(g_view_bak.host, tawcroot_rootfs_host_path,
	       sizeof g_view_bak.host);
	g_view_bak.n_binds = tawcroot_n_binds;
	memcpy(g_view_bak.binds, tawcroot_binds, sizeof g_view_bak.binds);
	g_view_bak.memo = tawcroot_path_memo_current();
	g_view_bak.exe_len = tawcroot_guest_exe_path_len;
	memcpy(g_view_bak.exe, tawcroot_guest_exe_path, sizeof g_view_bak.exe);
	__atomic_store_n(&g_view_backed, g_view_write_s + 1, __ATOMIC_RELEASE);
}

void tawcroot_view_write_end(void)
{
	__atomic_store_n(&g_view_seq, g_view_write_s + 2, __ATOMIC_SEQ_CST);
	__atomic_fetch_sub(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
}

/* host[pl..n) under `dst` (NULL: the root) as "/<dst>/<rest>". */
static long guest_abs_from(const char *host, size_t n, size_t pl,
			   const struct tawcroot_bind *b, char *out,
			   size_t out_cap)
{
	while (pl < n && host[pl] == '/') pl++;
	const char *dst = b ? b->dst : "";
	size_t dl = b ? b->dst_len : 0;
	size_t rl = n - pl;
	int    sep = dl && rl;
	size_t len = 1 + dl + (size_t)sep + rl;
	if (len >= out_cap) return TAWC_ENAMETOOLONG;
	size_t off = 0;
	out[off++] = '/';
	for (size_t i = 0; i < dl; i++) out[off++] = dst[i];
	if (sep) out[off++] = '/';
	for (size_t i = pl; i < n; i++) out[off++] = host[i];
	out[off] = 0;
	return (long)off;
}

static long guest_abs_once(const char *host, size_t n, char *out,
			   size_t out_cap)
{
	const struct tawcroot_bind *b;
	size_t pl = view_match(host, n, &b);
	if (pl == 0) return TAWC_ENOENT;
	return guest_abs_from(host, n, pl, b, out, out_cap);
}

long tawcroot_host_path_to_guest_abs(const char *host, size_t n,
				     char *out, size_t out_cap)
{
	if (!host || !out) return TAWC_EFAULT;
	long rv;
	uint32_t s;
	do {
		s = view_read_begin();
		rv = guest_abs_once(host, n, out, out_cap);
	} while (view_read_retry(s));
	return rv;
}

static long guest_abs_via_once(int route_fd, const char *host, size_t n,
			       char *out, size_t out_cap)
{
	if (route_fd == tawcroot_rootfs_fd &&
	    tawcroot_host_path_under(host, n, tawcroot_rootfs_host_path,
				     tawcroot_rootfs_host_path_len))
		return guest_abs_from(host, n, tawcroot_rootfs_host_path_len,
				      0, out, out_cap);
	for (size_t i = 0; i < tawcroot_n_binds; i++) {
		const struct tawcroot_bind *b = &tawcroot_binds[i];
		if (b->active && b->src_fd == route_fd &&
		    tawcroot_host_path_under(host, n, b->src, b->src_len))
			return guest_abs_from(host, n, b->src_len, b, out,
					      out_cap);
	}
	return guest_abs_once(host, n, out, out_cap);
}

long tawcroot_host_path_to_guest_abs_via(int route_fd, const char *host,
					 size_t n, char *out, size_t out_cap)
{
	if (!host || !out) return TAWC_EFAULT;
	long rv;
	uint32_t s;
	do {
		s = view_read_begin();
		rv = guest_abs_via_once(route_fd, host, n, out, out_cap);
	} while (view_read_retry(s));
	return rv;
}

int tawcroot_view_rootfs_fd(void)
{
	int fd;
	uint32_t s;
	do {
		s = view_read_begin();
		fd = tawcroot_rootfs_fd;
	} while (view_read_retry(s));
	return fd;
}

int tawcroot_host_path_under_rootfs(const char *host, size_t n)
{
	int under;
	uint32_t s;
	do {
		s = view_read_begin();
		under = tawcroot_host_path_under(host, n,
						 tawcroot_rootfs_host_path,
						 tawcroot_rootfs_host_path_len);
	} while (view_read_retry(s));
	return under;
}

static long view_fd_host_path_once(int fd, char *out, size_t out_cap)
{
	const char *src = 0;
	size_t len = 0;
	if (fd >= 0 && fd == tawcroot_rootfs_fd &&
	    tawcroot_rootfs_host_path_len > 0) {
		src = tawcroot_rootfs_host_path;
		len = tawcroot_rootfs_host_path_len;
	}
	for (size_t i = 0; !src && fd >= 0 && i < tawcroot_n_binds; i++) {
		if (tawcroot_binds[i].src_fd != fd) continue;
		src = tawcroot_binds[i].src;
		len = tawcroot_binds[i].src_len;
	}
	if (!src) return TAWC_ENOENT;
	if (len >= out_cap) return TAWC_ENAMETOOLONG;
	memcpy(out, src, len);
	out[len] = 0;
	return (long)len;
}

long tawcroot_view_fd_host_path(int fd, char *out, size_t out_cap)
{
	long rv;
	uint32_t s;
	do {
		s = view_read_begin();
		rv = view_fd_host_path_once(fd, out, out_cap);
	} while (view_read_retry(s));
	return rv;
}

size_t tawcroot_view_guest_exe(char *out, size_t cap)
{
	size_t n;
	uint32_t s;
	do {
		s = view_read_begin();
		n = tawcroot_guest_exe_path_len;
		if (n >= cap) n = 0;
		memcpy(out, tawcroot_guest_exe_path, n);
	} while (view_read_retry(s));
	out[n] = 0;
	return n;
}

void tawcroot_guest_exe_reanchor(const char *new_root)
{
	char  *exe = tawcroot_guest_exe_path;
	size_t n = new_root ? tawc_strlen(new_root) : 0;
	if (n <= 1 || !tawc_starts_with(exe, new_root) || exe[n] != '/') return;
	tawcroot_guest_exe_path_len -= n;
	memmove(exe, exe + n, tawcroot_guest_exe_path_len + 1);
}

static const char *view_below_once(int fd, const char *suffix,
				   const char *dir)
{
	if (fd != tawcroot_rootfs_fd) {
		const struct tawcroot_bind *b = 0;
		for (size_t i = 0; i < tawcroot_n_binds && !b; i++)
			if (tawcroot_binds[i].active &&
			    tawcroot_binds[i].src_fd == fd)
				b = &tawcroot_binds[i];
		if (!b || !tawc_starts_with(dir, b->dst)) return 0;
		dir += b->dst_len;
		if (*dir == 0) return suffix;
		if (*dir++ != '/') return 0;
	}
	if (!tawc_starts_with(suffix, dir)) return 0;
	suffix += tawc_strlen(dir);
	if (*suffix == 0) return suffix;
	return *suffix == '/' ? suffix + 1 : 0;
}

const char *tawcroot_view_below(int fd, const char *suffix, const char *dir)
{
	const char *rv;
	uint32_t s;
	do {
		s = view_read_begin();
		rv = view_below_once(fd, suffix, dir);
	} while (view_read_retry(s));
	return rv;
}

static void view_snapshot_once(struct tawcroot_view_snap *out)
{
	out->host_len = tawcroot_rootfs_fd >= 0
		? tawcroot_rootfs_host_path_len : 0;
	memcpy(out->host, tawcroot_rootfs_host_path, sizeof out->host);
	out->root_ro = tawcroot_root_ro;
	size_t nb = 0;
	for (size_t i = 0; i < tawcroot_n_binds; i++) {
		const struct tawcroot_bind *b = &tawcroot_binds[i];
		if (!b->active) continue;
		memcpy(out->binds[nb].src, b->src, sizeof b->src);
		memcpy(out->binds[nb].dst, b->dst, sizeof b->dst);
		out->binds[nb].read_only = b->read_only;
		nb++;
	}
	out->n_binds = nb;
}

void tawcroot_view_snapshot(struct tawcroot_view_snap *out)
{
	uint32_t s;
	do {
		s = view_read_begin();
		view_snapshot_once(out);
	} while (view_read_retry(s));
}

int tawcroot_host_path_in_ro_bind(const char *host, size_t n)
{
	if (!host) return 0;
	int ro;
	uint32_t s;
	do {
		s = view_read_begin();
		const struct tawcroot_bind *b;
		ro = view_match(host, n, &b) == 0 ? 0
		     : b ? b->read_only : tawcroot_root_ro;
	} while (view_read_retry(s));
	return ro;
}

long tawcroot_fd_to_guest_abs(int fd, char *out, size_t out_cap)
{
	if (fd < 0 || fd == AT_FDCWD) return TAWC_EINVAL;
	if (out_cap < 2) return TAWC_ENAMETOOLONG;

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *host = scratch->buf[0];
	long n = tawcroot_proc_fd_to_host_path(
		fd, host, TAWCROOT_PATH_SCRATCH_SIZE);
	if (n < 0) return n;

	return tawcroot_host_path_to_guest_abs(host, (size_t)n, out, out_cap);
}

long tawcroot_fd_deep_owner(int fd, int *ro)
{
	size_t longest;
	uint32_t s;
	do {
		s = view_read_begin();
		longest = tawcroot_rootfs_host_path_len;
		for (size_t i = 0; i < tawcroot_n_binds; i++)
			if (tawcroot_binds[i].active &&
			    tawcroot_binds[i].src_len > longest)
				longest = tawcroot_binds[i].src_len;
	} while (view_read_retry(s));

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *dots = scratch->buf[0];
	char *host = scratch->buf[1];
	/* "../" x k, doubling: O(log depth) probes. */
	for (size_t k = 1; 3 * k < TAWCROOT_PATH_SCRATCH_SIZE; k *= 2) {
		for (size_t i = 0; i < k; i++)
			memcpy(dots + 3 * i, "../", 3);
		dots[3 * k - 1] = 0;
		long up = tawc_openat(fd, dots, O_PATH | O_DIRECTORY | O_CLOEXEC,
				      0);
		if (up < 0) return up;
		long n = tawcroot_proc_fd_to_host_path(
			(int)up, host, TAWCROOT_PATH_SCRATCH_SIZE);
		tawc_close((int)up);
		if (n == TAWC_ENAMETOOLONG) continue;
		if (n < 0) return n;
		/* Past every prefix by a bind dst's length, so neither a
		 * view root nor a bind dst sits at or below this level. */
		if ((size_t)n < longest + sizeof tawcroot_binds[0].dst)
			return TAWC_ENAMETOOLONG;
		size_t pl;
		do {
			s = view_read_begin();
			const struct tawcroot_bind *b;
			pl = view_match(host, (size_t)n, &b);
			*ro = b ? b->read_only : tawcroot_root_ro;
		} while (view_read_retry(s));
		return pl ? (long)k : TAWC_ENOENT;
	}
	return TAWC_ENAMETOOLONG;
}

long tawcroot_path_add_bind(const char *src_host, const char *dst_guest,
                            int read_only)
{
	if (tawcroot_n_binds >= TAWCROOT_MAX_BINDS) return TAWC_ENOSPC;
	struct tawcroot_bind *b = &tawcroot_binds[tawcroot_n_binds];

	/* Store dst folded, the form routing compares against. Root is
	 * not a bind target. */
	{
		TAWCROOT_PATH_SCRATCH_AUTO(scratch);
		char *abs = scratch->buf[0];
		size_t off = 0;
		long e = tawc_str_append(abs, TAWCROOT_PATH_SCRATCH_SIZE,
					 &off, "/");
		if (!e) e = tawc_str_append(abs, TAWCROOT_PATH_SCRATCH_SIZE,
					    &off, dst_guest);
		if (e) return e;
		long fr = tawcroot_path_fold_absolute(abs, b->dst, sizeof b->dst);
		if (fr < 0) return fr;
	}
	size_t n = tawc_strlen(b->dst);
	if (n == 0) return TAWC_EINVAL;

	long fd = tawc_openat(AT_FDCWD, src_host,
			      O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
	if (fd < 0) return fd;

	long resv = tawcroot_fd_reserve((int)fd);
	if (resv < 0) {
		tawc_close((int)fd);
		return resv;
	}

	b->src_fd    = (int)resv;
	b->read_only = read_only ? 1 : 0;
	b->active    = 1;
	b->dst_len   = n;

	/* The kernel-canonical src (what /proc/self/fd will report for fds
	 * opened through the bind) is what reverse translation matches;
	 * it is also re-openable for the --exec-child ferry. */
	{
		long pn = tawcroot_proc_fd_to_host_path(b->src_fd, b->src,
		                                        sizeof b->src);
		if (pn <= 0)
			pn = tawc_str_copy(b->src, sizeof b->src, src_host);
		b->src_len = pn > 0 ? (size_t)pn : 0;
	}
	tawcroot_n_binds++;
	return 0;
}

void tawcroot_path_binds_reanchor(struct tawcroot_bind *binds, size_t n_binds,
				  const char *new_root)
{
	size_t rl = 0;
	if (new_root) {
		while (*new_root == '/') new_root++;
		rl = tawc_strlen(new_root);
	}
	for (size_t i = 0; i < n_binds; i++) {
		struct tawcroot_bind *b = &binds[i];
		if (!b->active) continue;
		if (new_root && rl == 0) continue;   /* chroot("/") */
		if (new_root && b->dst_len > rl && b->dst[rl] == '/' &&
		    memcmp(b->dst, new_root, rl) == 0) {
			b->dst_len -= rl + 1;
			memmove(b->dst, b->dst + rl + 1, b->dst_len + 1);
			continue;
		}
		b->active  = 0;
		b->dst_len = 0;
		b->dst[0]  = 0;
	}
}

long tawcroot_open_in_view(const char *guest_path)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	int base = AT_FDCWD;
	const char *p = guest_path;
	if (tawcroot_rootfs_fd >= 0) {
		char *suffix = scratch->buf[0];
		tawcroot_path_result r = tawcroot_path_translate(
			guest_path, suffix, TAWCROOT_PATH_SCRATCH_SIZE,
			TAWCROOT_PATH_FOLLOW, TAWCROOT_PATH_INTENT_READ);
		if (r.err) return r.err;
		if (suffix[0] == 0) return TAWC_EISDIR;
		base = r.base_fd;
		p = suffix;
	}
	/* execve takes regular files only: anything else but a directory
	 * (EISDIR, which callers map) is EACCES before any open, which for
	 * a FIFO or a tty could wait inside the handler. */
	struct stat st;
	if (TAWC_RAW(TAWC_SYS_fstatat, base, (long)p, (long)&st, 0, 0, 0) == 0 &&
	    !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
		return TAWC_EACCES;
	return tawc_openat(base, p, O_RDONLY | O_CLOEXEC, 0);
}

long tawcroot_deleted_cwd_to_guest_abs(char *out, size_t out_cap)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *host = scratch->buf[0];
	long n = tawc_readlinkat(AT_FDCWD, "/proc/self/cwd", host,
				 TAWCROOT_PATH_SCRATCH_SIZE);
	if (n < 0) return n;
	if (n >= TAWCROOT_PATH_SCRATCH_SIZE) return TAWC_ENAMETOOLONG;
	return tawcroot_host_path_to_guest_abs(host, (size_t)n, out, out_cap);
}

long tawcroot_cwd_to_guest_abs(char *out, size_t out_cap)
{
	if (tawcroot_rootfs_host_path_len == 0) return TAWC_ENOENT;

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *cwd = scratch->buf[0];
	long r = TAWC_RAW(TAWC_SYS_getcwd, (long)cwd,
			  TAWCROOT_PATH_SCRATCH_SIZE,
			  0, 0, 0, 0);
	if (r < 0) return r;
	if ((size_t)r == 0) return TAWC_ENOENT;

	/* The raw syscall's length counts the NUL. */
	size_t cwd_len = (size_t)r;
	while (cwd_len > 0 && cwd[cwd_len - 1] == 0) cwd_len--;

	return tawcroot_host_path_to_guest_abs(cwd, cwd_len, out, out_cap);
}

/* ---------------------------------------------------------------- */
/* /proc magic-link policy and RO companions, applied by              */
/* tawcroot_path_translate on top of tawcroot_path_walk.              */

static int view_has_ro_once(void)
{
	if (tawcroot_root_ro) return 1;
	for (size_t i = 0; i < tawcroot_n_binds; i++)
		if (tawcroot_binds[i].active && tawcroot_binds[i].read_only)
			return 1;
	return 0;
}

int tawcroot_view_has_ro(void)
{
	int ro;
	uint32_t s;
	do {
		s = view_read_begin();
		ro = view_has_ro_once();
	} while (view_read_retry(s));
	return ro;
}

/* 1 iff `fd` is the src fd of an active bind of host /proc — the one
 * place where a suffix can be a kernel magic link that re-opens an
 * inode with fresh access mode or resolves through to a host dir. */
static int fd_is_proc_bind(int fd)
{
	for (size_t i = 0; i < tawcroot_n_binds; i++) {
		const struct tawcroot_bind *b = &tawcroot_binds[i];
		if (!b->active || b->src_fd != fd) continue;
		return b->src_len == 5 && tawc_starts_with(b->src, "/proc");
	}
	return 0;
}

/* Kernel-side host target of the magic link suffix[0..ml) plus the
 * resolve-through remainder, into `tgt`. Returns its length, 0 when the
 * link is unreadable, -ENAMETOOLONG. */
static long magic_link_target(int base_fd, char *suffix, size_t ml,
				char *tgt)
{
	char saved = suffix[ml];
	suffix[ml] = 0;
	long ln = tawc_readlinkat(base_fd, suffix, tgt,
				  TAWCROOT_PATH_SCRATCH_SIZE);
	suffix[ml] = saved;
	if (ln <= 0 || ln >= (long)TAWCROOT_PATH_SCRATCH_SIZE) return 0;
	size_t pos = (size_t)ln;
	tgt[pos] = 0;
	if (saved) {
		if (tgt[pos - 1] == '/') pos--;      /* root "/" */
		long e = tawc_str_append(tgt, TAWCROOT_PATH_SCRATCH_SIZE, &pos,
					 suffix + ml);
		if (e) return e;
	}
	return (long)pos;
}

/* A bind's links into /proc: host /dev's fd and std{in,out,err} are
 * absolute links the kernel would resolve on the host, past the
 * magic-link policy (`/dev/fd/<reserved>/x`). A real chroot resolves
 * them in the chroot, so a traversed one is spliced and re-translated.
 * Returns the link name's length when `suf` (routed into a bind other
 * than /proc) starts with a traversed one, else 0. No syscalls. */
static size_t bind_proc_link_name(int base_fd, const char *suf,
				  tawcroot_path_mode mode)
{
	static const char *const names[] = { "fd", "stdin", "stdout", "stderr" };
	const size_t nn = sizeof names / sizeof names[0];
	size_t n = 0;
	while (suf[n] && suf[n] != '/') n++;
	if (!suf[n] && mode != TAWCROOT_PATH_FOLLOW) return 0;
	size_t i = 0;
	while (i < nn && !(tawc_strlen(names[i]) == n &&
			   memcmp(names[i], suf, n) == 0))
		i++;
	if (i == nn || base_fd == tawcroot_rootfs_fd) return 0;
	return n;
}

/* Its target, when that is /proc or under it: the length, else 0. */
static size_t bind_proc_link_target(int base_fd, char *suf, size_t cl,
				    char *tgt)
{
	char saved = suf[cl];
	suf[cl] = 0;
	long ln = tawc_readlinkat(base_fd, suf, tgt, TAWCROOT_PATH_SCRATCH_SIZE);
	suf[cl] = saved;
	if (ln < 5 || ln >= (long)TAWCROOT_PATH_SCRATCH_SIZE) return 0;
	tgt[ln] = 0;
	if (!tawc_starts_with(tgt, "/proc") || (tgt[5] && tgt[5] != '/'))
		return 0;
	return (size_t)ln;
}

/* Policy for a route through a /proc-bind magic link the KERNEL will
 * resolve with no knowledge of the guest view (`kind` is NONE unless
 * the link is traversed):
 *
 *  - containment: a CONTAIN link must resolve somewhere the guest can
 *    name — `cat /proc/1/root/etc/hostname` would otherwise read the
 *    host's. Out of view is -ENOENT. Non-path targets ("pipe:[…]")
 *    are the kernel's business and pass.
 *  - RO: a write through any magic link to an RO part of the view is
 *    -EROFS. open("/proc/self/fd/<n>", O_RDWR) on an fd opened O_RDONLY
 *    from an RO bind would otherwise re-open the inode writable (the
 *    host mount is RW); chmod through it, or a write via self/cwd/x
 *    after a cd into an RO bind, are the same hole.
 *
 * One readlink serves both, and only when one applies. */
static long check_magic_link(tawcroot_path_mode mode,
			     tawcroot_path_intent intent, int kind,
			     int base_fd, char *suffix, size_t ml)
{
	int contain = kind == TAWCROOT_PROC_MAGIC_CONTAIN;
	int ro = (intent != TAWCROOT_PATH_INTENT_READ ||
		  mode == TAWCROOT_PATH_PARENT_CREATE ||
		  mode == TAWCROOT_PATH_PARENT_REMOVE) && tawcroot_view_has_ro();
	if (!contain && !ro) return 0;

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *tgt = scratch->buf[0];
	long n = magic_link_target(base_fd, suffix, ml, tgt);
	if (n <= 0) return n;
	if (contain && tgt[0] == '/' &&
	    tawcroot_host_path_to_guest_abs(tgt, (size_t)n, scratch->buf[1],
					    TAWCROOT_PATH_SCRATCH_SIZE) < 0)
		return TAWC_ENOENT;
	if (ro && tawcroot_host_path_in_ro_bind(tgt, (size_t)n))
		return TAWC_EROFS;
	return 0;
}

/* EROFS errno fidelity: for leaf-must-exist writes (FOLLOW / NOFOLLOW
 * with WRITE intent: chmod, truncate, open-for-write, ...) the kernel
 * looks the target up before mnt_want_write, so a missing target is
 * ENOENT/ENOTDIR. CREATE intent and the PARENT modes keep EROFS. */
static long ro_refusal_errno(int base_fd, const char *suffix,
			     tawcroot_path_mode mode,
			     tawcroot_path_intent intent)
{
	if (intent != TAWCROOT_PATH_INTENT_WRITE ||
	    (mode != TAWCROOT_PATH_FOLLOW && mode != TAWCROOT_PATH_NOFOLLOW))
		return TAWC_EROFS;
	struct stat probe;
	long pr = TAWC_RAW(TAWC_SYS_fstatat, base_fd,
			   (long)(suffix[0] ? suffix : "."), (long)&probe,
			   mode == TAWCROOT_PATH_NOFOLLOW
				   ? AT_SYMLINK_NOFOLLOW : 0,
			   0, 0);
	if (pr == TAWC_ENOENT || pr == TAWC_ENOTDIR) return pr;
	return TAWC_EROFS;
}

/* Links the kernel would resolve with no knowledge of the view are
 * rewritten to guest paths and re-translated, so `..` and symlinks past
 * them clamp at the view root:
 *  - own root: /proc/self/root/X is /X to a chroot'd process;
 *  - own exe: the guest binary, not libtawcroot.so;
 *  - through any other /proc link (fd/<n>/x, cwd/x): its target plus
 *    remainder, reverse-translated (out of view: CONTAIN is -ENOENT, an
 *    own fd stays the kernel's);
 *  - a bind's link into /proc (/dev/fd/<n>/x): its target.
 * 1: the new guest path is in `rw`->buf[0]; 0: nothing to rewrite;
 * -errno. A bare leaf /proc link is left to check_magic_link, with its
 * length and kind in *ml and *kind. */
static long rewrite_link(int base_fd, char *suffix, tawcroot_path_mode mode,
			 struct tawcroot_path_scratch *rw, size_t *ml, int *kind)
{
	char *next = rw->buf[0];
	char *tgt  = rw->buf[1];
	size_t cut, hl;

	if (!fd_is_proc_bind(base_fd)) {
		cut = bind_proc_link_name(base_fd, suffix, mode);
		if (cut == 0) return 0;
		hl = bind_proc_link_target(base_fd, suffix, cut, tgt);
		if (hl == 0) return 0;
	} else {
		*ml = tawcroot_proc_magic_link_classify(
			suffix, mode == TAWCROOT_PATH_FOLLOW, kind);
		cut = *ml;
		switch (*kind) {
		case TAWCROOT_PROC_MAGIC_NONE:
			return 0;
		case TAWCROOT_PROC_MAGIC_HIDDEN:
			return TAWC_ENOENT;
		case TAWCROOT_PROC_MAGIC_ROOT_OWN:
			hl = 1;
			tgt[0] = '/';
			break;
		case TAWCROOT_PROC_MAGIC_EXE_OWN:
			hl = tawcroot_guest_exe_path_len;
			if (hl == 0) return 0;
			memcpy(tgt, tawcroot_guest_exe_path, hl);
			break;
		default:
			if (!suffix[cut]) return 0;
			long tn = magic_link_target(base_fd, suffix, cut, tgt);
			if (tn < 0) return tn;
			if (tn == 0 || tgt[0] != '/') return 0; /* the kernel's */
			long gn = tawcroot_host_path_to_guest_abs(
				tgt, (size_t)tn, next, TAWCROOT_PATH_SCRATCH_SIZE);
			if (gn >= 0) return 1;
			return gn == TAWC_ENOENT &&
			       *kind != TAWCROOT_PROC_MAGIC_CONTAIN ? 0 : gn;
		}
	}
	size_t pos = 0;
	tgt[hl] = 0;
	if (tawc_str_append(next, TAWCROOT_PATH_SCRATCH_SIZE, &pos, tgt) ||
	    tawc_str_append(next, TAWCROOT_PATH_SCRATCH_SIZE, &pos, suffix + cut))
		return TAWC_ENAMETOOLONG;
	return 1;
}

/* `..` at suffix[dd] inside a bind. What precedes it may run through
 * links only the kernel can resolve there (bind links name host paths),
 * so let it: open that directory, name it in the view and climb from
 * there. 1: the new guest path is in `rw`->buf[0]; -errno. A directory
 * outside the view has no parent the guest can name: -ENOENT. */
static long rewrite_bind_dotdot(int base_fd, char *suffix, long dd,
				struct tawcroot_path_scratch *rw)
{
	char *next = rw->buf[0];
	char *host = rw->buf[1];
	/* "<dir>/.": the kernel's `..` needs `dir` searchable. */
	suffix[dd + 1] = 0;
	long fd = tawc_openat(base_fd, suffix,
			      O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
	if (fd == TAWC_EACCES) tawcroot_rescue_note(base_fd, suffix);
	suffix[dd + 1] = '.';
	if (fd < 0) return fd;
	long n = tawcroot_proc_fd_to_host_path((int)fd, host,
					       TAWCROOT_PATH_SCRATCH_SIZE);
	tawc_close((int)fd);
	if (n >= 0)
		n = tawcroot_host_path_to_guest_abs_via(
			base_fd, host, (size_t)n, next,
			TAWCROOT_PATH_SCRATCH_SIZE);
	if (n >= 0)
		n = tawcroot_path_join(next, TAWCROOT_PATH_SCRATCH_SIZE,
				       suffix + dd);
	return n < 0 ? n : 1;
}

/* Is the last component of `path` `.` or `..`? */
static int ends_in_dots(const char *path)
{
	size_t n = tawc_strlen(path);
	while (n > 0 && path[n - 1] == '/') n--;
	size_t dots = 0;
	while (dots < n && path[n - 1 - dots] == '.') dots++;
	return (dots == 1 || dots == 2) &&
	       (dots == n || path[n - 1 - dots] == '/');
}

static tawcroot_path_result translate_once(const char *guest_path,
					   char *out_suffix, size_t out_cap,
					   tawcroot_path_mode mode,
					   tawcroot_path_intent intent)
{
	tawcroot_path_result r = { .base_fd = -1 };
	if (tawcroot_rootfs_fd < 0) {
		r.err = TAWC_ENOENT;
		return r;
	}

	/* Nothing can be created, moved or removed at `.` or `..`: the
	 * kernel refuses by the last component. Resolve the directory, then
	 * hand it on as "<dir>/." for the same refusal. */
	int dots = (mode == TAWCROOT_PATH_PARENT_CREATE ||
		    mode == TAWCROOT_PATH_PARENT_REMOVE) &&
		   ends_in_dots(guest_path);
	if (dots) {
		mode   = TAWCROOT_PATH_FOLLOW;
		intent = TAWCROOT_PATH_INTENT_CREATE;
	}

	/* Each pass strips one link or one run of `..`; running out of
	 * hops must fail, never fall through to the kernel. A final suffix
	 * holds no `..`. */
	struct tawcroot_path_scratch *rw = 0;
	const char *path = guest_path;
	size_t ml = 0;
	int kind = TAWCROOT_PROC_MAGIC_NONE;
	for (int hop = 0; ; hop++) {
		r = tawcroot_path_walk(path, out_suffix, out_cap, mode, intent);
		ml = 0;
		kind = TAWCROOT_PROC_MAGIC_NONE;
		if (r.err || r.base_fd == tawcroot_rootfs_fd) break;
		if (!rw) rw = tawcroot_path_scratch_acquire();
		long dd = tawcroot_path_find_dotdot(out_suffix);
		long n = rewrite_link(r.base_fd, out_suffix, mode, rw, &ml,
				      &kind);
		if (n == 0 && dd >= 0)
			n = rewrite_bind_dotdot(r.base_fd, out_suffix, dd, rw);
		if (n < 0) r.err = n;
		if (n <= 0) break;
		if (hop >= TAWC_SYMLOOP_MAX) { r.err = TAWC_ELOOP; break; }
		path = rw->buf[0];
	}
	tawcroot_path_scratch_release(rw);

	/* The walk's EROFS is the only error with a valid route. */
	if (r.err == TAWC_EROFS)
		r.err = ro_refusal_errno(r.base_fd, out_suffix, mode, intent);
	else if (r.err == 0 && ml)
		r.err = check_magic_link(mode, intent, kind, r.base_fd,
					 out_suffix, ml);
	if (dots && r.err == 0) {
		size_t n = tawc_strlen(out_suffix);
		const char *tail = n && out_suffix[n - 1] != '/' ? "/." : ".";
		r.err = tawc_str_append(out_suffix, out_cap, &n, tail);
	}
	return r;
}

tawcroot_path_result tawcroot_path_translate(const char *guest_path,
					     char *out_suffix, size_t out_cap,
					     tawcroot_path_mode mode,
					     tawcroot_path_intent intent)
{
	tawcroot_path_result r = { .base_fd = -1 };
	if (!guest_path || !out_suffix || out_cap == 0) {
		r.err = TAWC_EFAULT;
		return r;
	}
	uint32_t s;
	do {
		s = view_read_begin();
		r = translate_once(guest_path, out_suffix, out_cap, mode,
				   intent);
	} while (view_read_retry(s));
	/* THE recording point for the DAC-override rescue (rescue.h):
	 * every path-bearing handler funnels through here. */
	if (r.err == 0) tawcroot_rescue_note(r.base_fd, out_suffix);
	return r;
}
