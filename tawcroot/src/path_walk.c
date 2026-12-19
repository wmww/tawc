/* One translation pass over the current root view: normalize, the
 * rootfs symlink walk with its bind routing (and the well-known-link
 * memo), then the central RO check. Binds come first: they replace a
 * subtree of the guest view, so the rootfs walk may not steer a path a
 * bind owns.
 *
 * The walk readlinks each prefix left to right (the leaf too in FOLLOW
 * mode) and splices a symlink's target in. `..` stays in the path until
 * the walk reaches it, so it pops a resolved directory, as in the
 * kernel, not the name of a link. Scratch buffers come from
 * path_scratch.c: this runs on the guest's signal stack. */

#include <stddef.h>
#include <stdint.h>

#include "errno_neg.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_scratch.h"
#include "path_walk.h"
#include "raw_sys.h"
#include "rescue.h"
#include "sysnr.h"
#include "tawc_string.h"

static int is_dotdot(const char *p)
{
	return p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == 0);
}

long tawcroot_path_find_dotdot(const char *path)
{
	for (size_t i = 0; path[i]; i++)
		if ((i == 0 || path[i - 1] == '/') && is_dotdot(path + i))
			return (long)i;
	return -1;
}

/* Where the parent of the path suf[0..len) ends (0: the root). */
static size_t parent_len(const char *suf, size_t len)
{
	while (len > 0 && suf[len - 1] != '/') len--;
	return len ? len - 1 : 0;
}

/* Copy an absolute path without `.`, slash runs and leading `..` (the
 * root is its own parent); no leading or trailing '/' in the output.
 * Other `..` pop the component before them under `fold`, else stay. */
static long copy_components(const char *path, char *out, size_t cap, int fold)
{
	if (cap == 0) return TAWC_ENAMETOOLONG;
	size_t n = 0;
	for (const char *p = path;;) {
		while (*p == '/') p++;
		if (!*p) break;
		const char *q = p;
		while (*q && *q != '/') q++;
		size_t len = (size_t)(q - p);
		if (is_dotdot(p) && (fold || n == 0)) {
			n = parent_len(out, n);
		} else if (!(len == 1 && p[0] == '.')) {
			if (n + (n ? 1 : 0) + len + 1 > cap)
				return TAWC_ENAMETOOLONG;
			if (n) out[n++] = '/';
			memcpy(out + n, p, len);
			n += len;
		}
		p = q;
	}
	out[n] = 0;
	return 0;
}

long tawcroot_path_fold_absolute(const char *path, char *out, size_t out_cap)
{
	if (path[0] != '/') return TAWC_ENOENT;
	return copy_components(path, out, out_cap, 1);
}

/* The form the walk works on: `..` stay, to be resolved there. */
static long normalize(const char *path, char *out, size_t cap)
{
	return copy_components(path, out, cap, 0);
}

/* Shorten `suf` to suf[0..keep) plus the tail at `rest` (in `suf`). */
static void close_gap(char *suf, size_t keep, const char *rest)
{
	while (*rest == '/') rest++;
	if (*rest && keep) suf[keep++] = '/';
	memmove(suf + keep, rest, tawc_strlen(rest) + 1);
}

/* Past the leading `..` of `rel` and any `.` and '/' before it; NULL
 * when `rel` does not start by climbing. */
static const char *skip_climb(const char *rel)
{
	while (rel[0] == '/' || (rel[0] == '.' && rel[1] == '/')) rel++;
	return is_dotdot(rel) ? rel + 2 : 0;
}

long tawcroot_path_join(char *dir, size_t cap, const char *rel)
{
	size_t len = tawc_strlen(dir);
	while (len > 0 && dir[len - 1] == '/') len--;
	int climbed = 0;
	for (const char *p; (p = skip_climb(rel)); rel = p, climbed = 1)
		len = parent_len(dir, len);
	while (climbed && *rel == '/') rel++;
	if (climbed && !*rel) rel = ".";
	long e = tawc_str_append(dir, cap, &len, "/");
	if (!e) e = tawc_str_append(dir, cap, &len, rel);
	return e;
}

/* Replace component suf[start..end) by a symlink target into `tmp`, as
 * an absolute path for normalize: "/<prefix>/<target><rest>", or
 * "/<target><rest>" when the target is absolute. Slash runs are left to
 * it. */
static long splice_target(const char *suf, size_t len, size_t start,
			  size_t end, const char *target, size_t tlen,
			  char *tmp, size_t cap)
{
	size_t keep = target[0] == '/' ? 0 : start;
	if (1 + keep + tlen + (len - end) >= cap) return TAWC_ENAMETOOLONG;
	size_t pos = 0;
	tmp[pos++] = '/';
	memcpy(tmp + pos, suf, keep);
	pos += keep;
	memcpy(tmp + pos, target, tlen);
	pos += tlen;
	memcpy(tmp + pos, suf + end, len - end);
	pos += len - end;
	tmp[pos] = 0;
	return 0;
}

/* Well-known-symlink memo: the readlink targets of the typical rootfs
 * links (lib -> usr/lib, ...), read once per root view so the walk
 * skips the syscall for the most common first components. Stale if the
 * guest replaces one of these links mid-process (accepted). Two sets,
 * swapped by pointer on rebuild (chroot), so a concurrent walk reads a
 * complete set; a walk spanning two rebuilds is not covered. */
#define MEMO_MAX 8

struct memo {
	unsigned char src_len, target_len;
	char src[16];
	char target[128];
};

struct memo_set {
	size_t      n;
	struct memo e[MEMO_MAX];
};

static struct memo_set        g_memo_sets[2];
static const struct memo_set *g_memo;

void tawcroot_path_memoize_well_known(void)
{
	static const char *const names[] = {
		"lib", "lib64", "usr/lib64", "bin", "sbin", "usr/sbin", "var/run",
	};
	struct memo_set *set = g_memo == &g_memo_sets[0] ? &g_memo_sets[1]
							 : &g_memo_sets[0];
	set->n = 0;
	for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
		struct memo *m = &set->e[set->n];
		long n = TAWC_RAW(TAWC_SYS_readlinkat, tawcroot_rootfs_fd,
				  (long)names[i], (long)m->target,
				  (long)sizeof m->target, 0, 0);
		if (n <= 0 || (size_t)n >= sizeof m->target) continue;
		m->target_len = (unsigned char)n;
		m->src_len = (unsigned char)tawc_str_copy(m->src, sizeof m->src,
							  names[i]);
		set->n++;
	}
	__atomic_store_n(&g_memo, set, __ATOMIC_RELEASE);
}

const void *tawcroot_path_memo_current(void)
{
	return __atomic_load_n(&g_memo, __ATOMIC_ACQUIRE);
}

void tawcroot_path_memo_restore(const void *memo)
{
	__atomic_store_n(&g_memo, (const struct memo_set *)memo,
			 __ATOMIC_RELEASE);
}

/* Memoized target of the prefix suf[0..len) into `out`, or -1. */
static long memo_readlink(const struct memo_set *set, const char *suf,
			  size_t len, char *out)
{
	if (!set) return -1;
	for (size_t i = 0; i < set->n; i++) {
		const struct memo *m = &set->e[i];
		if (m->src_len != len || memcmp(m->src, suf, len) != 0)
			continue;
		memcpy(out, m->target, m->target_len);
		return m->target_len;
	}
	return -1;
}

/* Readlink a hardlink-emulation link object by token. A store still
 * LATENT is opened here, on the first token actually met. */
static long readlink_store(const char *tok, char *out, size_t cap)
{
	int fd = tawcroot_store_link_fd;
	if (fd < 0) fd = tawcroot_linkstore_latent_upgrade();
	if (fd < 0) return TAWC_ENOENT;
	return TAWC_RAW(TAWC_SYS_readlinkat, fd, (long)tok, (long)out,
			(long)cap, 0, 0);
}

/* The bind that owns `suf`: the one with the longest dst that is it or
 * a component-boundary prefix of it ("system" must not take
 * "system_ext"), or NULL. A `..` out of a bind's root goes to the
 * parent of its dst: those are popped here, setting *popped. */
static const struct tawcroot_bind *route_bind(char *suf, int *popped)
{
	for (;;) {
		size_t suf_len = tawc_strlen(suf);
		const struct tawcroot_bind *best = 0;
		for (size_t i = 0; i < tawcroot_n_binds; i++) {
			const struct tawcroot_bind *b = &tawcroot_binds[i];
			if (!b->active) continue;
			if (b->dst_len > suf_len) continue;
			if (memcmp(suf, b->dst, b->dst_len) != 0) continue;
			if (suf_len > b->dst_len && suf[b->dst_len] != '/')
				continue;
			if (!best || b->dst_len > best->dst_len) best = b;
		}
		if (!best || !suf[best->dst_len] ||
		    !is_dotdot(suf + best->dst_len + 1))
			return best;
		close_gap(suf, parent_len(suf, best->dst_len),
			  suf + best->dst_len + 3);
		*popped = 1;
	}
}

/* Kernel trailing-slash semantics (fs/namei.c): a trailing '/' or '/.'
 * forces LOOKUP_FOLLOW | LOOKUP_DIRECTORY on the last step, even under
 * NOFOLLOW. normalize erases those bytes, so the walk detects them on
 * the raw path, follows the leaf itself (the kernel must not chase an
 * unclamped rootfs symlink), and re-appends one '/' so the kernel
 * applies the directory rule with its own errnos. The PARENT modes keep
 * the leaf verbatim, as the kernel does. A trailing `..` is not a
 * marker: what it resolves to is a real directory. */
static int has_trailing_dir_marker(const char *p)
{
	size_t n = tawc_strlen(p);
	return n > 1 && (p[n - 1] == '/' || (p[n - 1] == '.' && p[n - 2] == '/'));
}

/* 0 iff suf[0..len) is a directory the kernel would look `..` up in;
 * suf[len..] is a `/..` component. readlink("<dir>/.") is EINVAL for a
 * searchable directory and the right errno for anything else. On
 * -EACCES `suf` is cut there. */
static long check_dotdot_parent(int root_fd, char *suf, size_t len)
{
	char c;
	suf[len + 2] = 0;
	long n = TAWC_RAW(TAWC_SYS_readlinkat, root_fd, (long)suf, (long)&c,
			  1, 0, 0);
	if (n == TAWC_EACCES) return n;
	suf[len + 2] = '.';
	if (n == TAWC_EINVAL) return 0;
	return n < 0 ? n : TAWC_ENOENT;
}

/* Rewrite `suf` to "<token><rest>", relative to the store's link/. The
 * object is a file: `rest` must ENOTDIR, and a `..` in it may not reach
 * the kernel. */
static long rebase_on_store(char *suf, size_t cap, size_t end,
			    const char *tok, char *tmp)
{
	if (tawcroot_path_find_dotdot(suf + end) >= 0) return TAWC_ENOTDIR;
	size_t pos = 0;
	long e = tawc_str_append(tmp, TAWCROOT_PATH_SCRATCH_SIZE, &pos, tok);
	if (!e) e = tawc_str_append(tmp, TAWCROOT_PATH_SCRATCH_SIZE, &pos,
				    suf + end);
	if (!e) e = tawc_str_copy(suf, cap, tmp);
	return e < 0 ? e : 0;
}

/* Where a walk ended: at most one of `bind` and `on_store`. */
struct walk_end {
	const struct tawcroot_bind *bind;  /* `suf` still names the dst */
	int on_store;                      /* `suf` is relative to link/ */
	int dir_marker;                    /* a followed leaf's target ended
	                                    * in '/' or '/.' */
};

/* Resolve symlinks and `..` in `suf` (normalized, rootfs-relative) in
 * place, readlinking against `root_fd`. Parents are always followed;
 * the leaf only in FOLLOW mode.
 *
 * Reaching a bind stops the walk: the rootfs's shadowed entries under
 * the mount point play no part, and `..` may remain past the dst.
 * Otherwise the result holds no `..`. A missing component stops the walk
 * with success (the syscall reports the kernel's own error) unless a
 * `..` follows. Any other readlink error is returned; on -EACCES `suf`
 * is cut to the prefix whose lookup was denied. -ELOOP past
 * TAWC_SYMLOOP_MAX links, -ENAMETOOLONG when a splice overflows `cap`.
 *
 * Hardlink emulation (linkstore.h): a `tawcroot:link:<token>` target is
 * an opaque literal, never a path. A symlink object (hardlink of a
 * symlink) splices its own target, relative to the NAME's parent like a
 * real hardlinked symlink; anything else ends the walk on the store. */
static long walk_rootfs(int root_fd, char *suf, size_t cap,
			tawcroot_path_mode mode, struct walk_end *out)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *target = scratch->buf[0];
	char *tmp    = scratch->buf[1];
	int   hops   = 0;
	/* suf[0..i) is walked: no links, no `..`. `is_dir`: it is also
	 * known to be a searchable directory. */
	size_t i      = 0;
	int    is_dir = 1;
	int    reroute = 1;
	const struct memo_set *memo = __atomic_load_n(&g_memo, __ATOMIC_ACQUIRE);

	for (;;) {
		/* Only a rewrite of `suf` can bring it under a bind. */
		if (reroute) {
			int popped = 0;
			out->bind = route_bind(suf, &popped);
			if (out->bind) return 0;
			if (popped) {
				i = 0;
				is_dir = 1;
			}
			reroute = 0;
		}
		if (suf[i] == '/') i++;
		if (!suf[i]) return 0;
		size_t start = i;
		while (suf[i] && suf[i] != '/') i++;
		size_t end = i;

		if (is_dotdot(suf + start)) {
			size_t len = start ? start - 1 : 0;
			long e = is_dir ? 0
				: check_dotdot_parent(root_fd, suf, len);
			if (e) return e;
			i = parent_len(suf, len);
			close_gap(suf, i, suf + end);
			is_dir = 1;
			reroute = 1;
			continue;
		}

		/* NOFOLLOW / PARENT_*: the syscall takes the leaf as-is. */
		if (!suf[end] && mode != TAWCROOT_PATH_FOLLOW) return 0;

		long n = memo_readlink(memo, suf, end, target);
		if (n < 0) {
			char saved = suf[end];
			suf[end] = 0;
			/* Full buffer: a return of its size means truncated. */
			n = TAWC_RAW(TAWC_SYS_readlinkat, root_fd, (long)suf,
				     (long)target, TAWCROOT_PATH_SCRATCH_SIZE,
				     0, 0);
			suf[end] = saved;
		}

		if (n == TAWC_EINVAL) {              /* not a symlink */
			is_dir = 0;
			continue;
		}
		if (n == TAWC_ENOENT)                /* the syscall reports it */
			return tawcroot_path_find_dotdot(suf + end) < 0 ? 0 : n;
		if (n == TAWC_EACCES) suf[end] = 0;  /* the denied prefix */
		if (n < 0) return n;
		if (n == 0) return TAWC_ENOENT;      /* empty target */
		if ((size_t)n == TAWCROOT_PATH_SCRATCH_SIZE)
			return TAWC_ENAMETOOLONG;
		target[n] = 0;
		if (++hops > TAWC_SYMLOOP_MAX) return TAWC_ELOOP;

		const char *tok;
		const char *splice = target;
		if (tawcroot_link_target_is_token(target, &tok)) {
			char *st = scratch->buf[2];
			n = readlink_store(tok, st, TAWCROOT_PATH_SCRATCH_SIZE);
			if (n <= 0 || (size_t)n >= TAWCROOT_PATH_SCRATCH_SIZE) {
				out->on_store = 1;
				return rebase_on_store(suf, cap, end, tok, tmp);
			}
			st[n] = 0;
			splice = st;
		}

		if (!suf[end] && has_trailing_dir_marker(splice))
			out->dir_marker = 1;
		long e = splice_target(suf, tawc_strlen(suf), start, end, splice,
				       (size_t)n, tmp, TAWCROOT_PATH_SCRATCH_SIZE);
		if (!e) e = normalize(tmp, suf, cap);
		if (e < 0) return e;
		/* A relative target leaves the walked prefix (the directory
		 * holding the link) alone; an absolute one restarts. */
		i = splice[0] == '/' || start == 0 ? 0 : start - 1;
		is_dir = 1;
		reroute = 1;
	}
}

/* An empty suffix (root or bind dst) stays empty: it means base_fd. */
static long append_dir_slash(char *suf, size_t cap)
{
	size_t n = tawc_strlen(suf);
	if (n == 0) return 0;
	if (n + 2 > cap) return TAWC_ENAMETOOLONG;
	suf[n]     = '/';
	suf[n + 1] = 0;
	return 0;
}

tawcroot_path_result tawcroot_path_walk(const char *guest_path,
				       char *out_suffix, size_t out_cap,
				       tawcroot_path_mode mode,
				       tawcroot_path_intent intent)
{
	tawcroot_path_result r = { .base_fd = tawcroot_rootfs_fd };
	const int root_fd = r.base_fd;

	/* An empty pathname is ENOENT on every path syscall (AT_EMPTY_PATH
	 * callers never get here); it must not resolve to the cwd. */
	if (guest_path[0] == 0) {
		r.err = TAWC_ENOENT;
		return r;
	}

	int dir_marker = has_trailing_dir_marker(guest_path);
	tawcroot_path_mode walk_mode =
		(dir_marker && mode == TAWCROOT_PATH_NOFOLLOW)
		? TAWCROOT_PATH_FOLLOW : mode;

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);

	const char *abs = guest_path;
	long e = 0;
	if (guest_path[0] != '/') {
		char *joined = scratch->buf[0];
		e = tawcroot_cwd_to_guest_abs(joined, TAWCROOT_PATH_SCRATCH_SIZE);
		/* A deleted cwd has no name, but still a parent. */
		if (e == TAWC_ENOENT && skip_climb(guest_path))
			e = tawcroot_deleted_cwd_to_guest_abs(
				joined, TAWCROOT_PATH_SCRATCH_SIZE);
		if (e >= 0)
			e = tawcroot_path_join(joined, TAWCROOT_PATH_SCRATCH_SIZE,
					       guest_path);
		abs = joined;
	}
	if (e >= 0) e = normalize(abs, out_suffix, out_cap);
	if (e < 0) { r.err = e; return r; }

	struct walk_end end = { .dir_marker = dir_marker };
	e = walk_rootfs(root_fd, out_suffix, out_cap, walk_mode, &end);
	/* An unsearchable directory on the way: hand the walked part to the
	 * DAC-override rescue so a fake-root retry can widen it. Its
	 * components are verified symlink-free except the denied last one,
	 * which the rescue's widen_one stats NOFOLLOW before any chmod, so
	 * widening never follows a link off the view. */
	if (e == TAWC_EACCES) tawcroot_rescue_note(root_fd, out_suffix);
	if (e < 0) { r.err = e; return r; }

	int ro = tawcroot_root_ro, final = 1;
	if (end.on_store) {
		int sfd = tawcroot_store_link_fd;
		if (sfd < 0) sfd = tawcroot_linkstore_latent_upgrade();
		if (sfd < 0) { r.err = TAWC_ENOENT; return r; }
		r.base_fd = sfd;
		ro = 0;
	} else if (end.bind) {
		r.base_fd = end.bind->src_fd;
		ro = end.bind->read_only;
		close_gap(out_suffix, 0, out_suffix + end.bind->dst_len);
		final = tawcroot_path_find_dotdot(out_suffix) < 0;
	}

	/* THE read-only enforcement point: handlers only declare intent.
	 * Only the final route counts; a store rebase is never RO. The
	 * mutating modes force write intent whatever was declared. */
	int write = intent != TAWCROOT_PATH_INTENT_READ ||
		    mode == TAWCROOT_PATH_PARENT_CREATE ||
		    mode == TAWCROOT_PATH_PARENT_REMOVE;
	if (final && ro && write) {
		r.err = TAWC_EROFS;
		return r;
	}
	r.ro = ro;
	if (end.dir_marker) r.err = append_dir_slash(out_suffix, out_cap);
	return r;
}
