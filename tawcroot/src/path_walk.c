/* One translation pass over the current root view: fold, bind
 * routing, the rootfs symlink walk (with the well-known-link memo),
 * then the central RO check. Binds come first: they replace a subtree
 * of the guest view, so the rootfs walk may not steer a path a bind
 * owns.
 *
 * The walk readlinks each prefix left to right (the leaf too in FOLLOW
 * mode); a symlink's target is spliced in, the path re-folded so its
 * `..`/`.` collapse, and the walk resumes after whatever walked prefix
 * survived. Scratch buffers come from path_scratch.c: this runs on the
 * guest's signal stack. */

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

/* tawcroot_path_fold_absolute: emit kept components straight into
 * `out`, with a stack of component start offsets so `..` rewinds (and
 * clamps at the root). No syscalls. */

#define TAWC_PATH_MAX  4096
#define MAX_COMPONENTS 256

long tawcroot_path_fold_absolute(const char *path, char *out, size_t out_cap)
{
	if (out_cap == 0) return TAWC_ENAMETOOLONG;

	uint16_t starts[MAX_COMPONENTS];
	size_t depth = 0;

	const char *p = path;
	if (*p != '/') return TAWC_ENOENT;
	p++;                           /* skip leading '/' */

	size_t out_len = 0;

	while (*p) {
		const char *q = p;
		while (*q && *q != '/') q++;
		size_t comp_len = (size_t)(q - p);

		if (comp_len == 0) {
			/* run of `/` — skip */
		} else if (comp_len == 1 && p[0] == '.') {
			/* skip */
		} else if (comp_len == 2 && p[0] == '.' && p[1] == '.') {
			if (depth > 0) {
				depth--;
				out_len = starts[depth];
			}
			/* else: clamp at root */
		} else {
			if (depth >= MAX_COMPONENTS)  return TAWC_ENAMETOOLONG;
			size_t need = out_len + (out_len ? 1 : 0) + comp_len + 1;
			if (need > out_cap || need > TAWC_PATH_MAX)
				return TAWC_ENAMETOOLONG;
			starts[depth] = (uint16_t)out_len;
			depth++;
			if (out_len)
				out[out_len++] = '/';
			for (size_t i = 0; i < comp_len; i++)
				out[out_len++] = p[i];
		}

		p = q;
		while (*p == '/') p++;
	}

	if (out_len >= out_cap) return TAWC_ENAMETOOLONG;
	out[out_len] = 0;
	return 0;
}

#define TAWC_SYMLOOP_MAX 40   /* the kernel's MAXSYMLINKS */

/* Replace component suf[start..end) by a symlink target into `tmp`, as
 * an absolute path for the fold: "/<prefix>/<target><rest>", or
 * "/<target><rest>" when the target is absolute. Slash runs are left to
 * the fold. */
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

/* A bind mounted at exactly suf[0..len)? The rootfs's own entries
 * under a bind dst are shadowed and must not steer the walk. */
static int is_bind_dst(const char *suf, size_t len)
{
	for (size_t i = 0; i < tawcroot_n_binds; i++) {
		const struct tawcroot_bind *b = &tawcroot_binds[i];
		if (b->active && b->dst_len == len &&
		    memcmp(b->dst, suf, len) == 0)
			return 1;
	}
	return 0;
}

long tawcroot_path_resolve_symlinks(int root_fd, char *suf, size_t cap,
				    tawcroot_path_mode mode, int *token_hit)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *target = scratch->buf[0];
	char *tmp    = scratch->buf[1];
	int   hops   = 0;
	size_t i     = 0;
	const struct memo_set *memo = __atomic_load_n(&g_memo, __ATOMIC_ACQUIRE);

	for (;;) {
		size_t len = tawc_strlen(suf);
		while (i < len && suf[i] == '/') i++;
		if (i >= len) return 0;
		size_t start = i;
		while (i < len && suf[i] != '/') i++;
		size_t end = i;
		/* NOFOLLOW / PARENT_*: the syscall takes the leaf as-is. */
		if (end >= len && mode != TAWCROOT_PATH_FOLLOW) return 0;
		/* A splice landed in a bind: the caller routes the rest. */
		if (is_bind_dst(suf, end)) return 0;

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

		if (n == TAWC_EINVAL) continue;      /* not a symlink */
		if (n == TAWC_ENOENT) return 0;      /* the syscall reports it */
		if (n == TAWC_EACCES) suf[end] = 0;  /* the denied prefix */
		if (n < 0) return n;
		if (n == 0) return TAWC_ENOENT;      /* empty target */
		if ((size_t)n == TAWCROOT_PATH_SCRATCH_SIZE)
			return TAWC_ENAMETOOLONG;
		target[n] = 0;
		if (++hops > TAWC_SYMLOOP_MAX) return TAWC_ELOOP;

		/* Hardlink-emulation token: an opaque literal, never a path.
		 * A symlink object (hardlink of a symlink) splices its own
		 * target and the walk goes on, relative to the NAME's parent
		 * like a real hardlinked symlink. Anything else rebases on
		 * the store: the suffix becomes the token plus any trailing
		 * components (a file used as a directory must ENOTDIR). */
		const char *tok;
		const char *splice = target;
		if (tawcroot_link_target_is_token(target, &tok)) {
			char *st = scratch->buf[2];
			n = readlink_store(tok, st, TAWCROOT_PATH_SCRATCH_SIZE);
			if (n <= 0 || (size_t)n >= TAWCROOT_PATH_SCRATCH_SIZE) {
				size_t pos = 0;
				long e = tawc_str_append(
					tmp, TAWCROOT_PATH_SCRATCH_SIZE, &pos, tok);
				if (!e) e = tawc_str_append(
					tmp, TAWCROOT_PATH_SCRATCH_SIZE, &pos,
					suf + end);
				if (!e) e = tawc_str_copy(suf, cap, tmp);
				if (e < 0) return e;
				*token_hit = 1;
				return 0;
			}
			splice = st;
		}

		long e = splice_target(suf, len, start, end, splice, (size_t)n,
				       tmp, TAWCROOT_PATH_SCRATCH_SIZE);
		if (!e) e = tawcroot_path_fold_absolute(tmp, suf, cap);
		if (e < 0) return e;
		/* Resume after the longest already-walked (symlink-free)
		 * prefix the new path still starts with: tmp+1 holds the old
		 * prefix for a relative target; an absolute one restarts. */
		const char *pre = tmp + 1;
		size_t plen = (splice[0] == '/' || start == 0) ? 0 : start - 1;
		i = 0;
		while (i < plen && suf[i] == pre[i]) i++;
		while (i > 0 && !((i == plen || pre[i] == '/') &&
				  (suf[i] == '/' || suf[i] == 0)))
			i--;
	}
}

/* Route the folded suffix into the bind with the longest dst that is
 * it or a component-boundary prefix of it ("system" must not take
 * "system_ext"), rewriting base_fd and suffix. Returns the bind or
 * NULL. */
static const struct tawcroot_bind *route_through_binds(
				tawcroot_path_result *r, char *suf)
{
	size_t suf_len = tawc_strlen(suf);
	const struct tawcroot_bind *best = 0;
	for (size_t i = 0; i < tawcroot_n_binds; i++) {
		const struct tawcroot_bind *b = &tawcroot_binds[i];
		if (!b->active) continue;
		if (b->dst_len > suf_len) continue;
		if (memcmp(suf, b->dst, b->dst_len) != 0) continue;
		if (suf_len > b->dst_len && suf[b->dst_len] != '/') continue;
		if (!best || b->dst_len > best->dst_len) best = b;
	}
	if (!best) return 0;

	r->base_fd = best->src_fd;
	size_t k = best->dst_len;
	while (suf[k] == '/') k++;
	size_t j = 0;
	while (suf[k]) suf[j++] = suf[k++];
	suf[j] = 0;
	return best;
}

/* Kernel trailing-slash semantics (fs/namei.c): a trailing '/' or '/.'
 * forces LOOKUP_FOLLOW | LOOKUP_DIRECTORY on the last step, even under
 * NOFOLLOW. The fold erases those bytes, so the walk detects them on
 * the raw path, follows the leaf itself (the kernel must not chase an
 * unclamped rootfs symlink), and re-appends one '/' so the kernel
 * applies the directory rule with its own errnos. The PARENT modes keep
 * the leaf verbatim, as the kernel does. A trailing `..` is not a
 * marker: it folds away (status.md, `..`-after-symlink divergence). */
static int has_trailing_dir_marker(const char *p)
{
	size_t n = tawc_strlen(p);
	return n > 1 && (p[n - 1] == '/' || (p[n - 1] == '.' && p[n - 2] == '/'));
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

/* "<cwd_abs>/<rel>" into `out`; the fold collapses any "//". */
static long join_cwd_rel(const char *cwd_abs, const char *rel,
			 char *out, size_t out_cap)
{
	size_t off = 0;
	long e = tawc_str_append(out, out_cap, &off, cwd_abs);
	if (!e && (off == 0 || out[off - 1] != '/'))
		e = tawc_str_append(out, out_cap, &off, "/");
	if (!e) e = tawc_str_append(out, out_cap, &off, rel);
	return e;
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

	long e;
	if (guest_path[0] != '/') {
		char *cwd_abs = scratch->buf[0];
		e = tawcroot_cwd_to_guest_abs(cwd_abs, TAWCROOT_PATH_SCRATCH_SIZE);
		if (e >= 0)
			e = join_cwd_rel(cwd_abs, guest_path, scratch->buf[1],
					 TAWCROOT_PATH_SCRATCH_SIZE);
		if (e >= 0)
			e = tawcroot_path_fold_absolute(scratch->buf[1],
							out_suffix, out_cap);
	} else {
		e = tawcroot_path_fold_absolute(guest_path, out_suffix, out_cap);
	}
	if (e < 0) { r.err = e; return r; }

	const struct tawcroot_bind *matched = route_through_binds(&r, out_suffix);
	if (!matched) {
		int token_hit = 0;
		e = tawcroot_path_resolve_symlinks(root_fd, out_suffix, out_cap,
						   walk_mode, &token_hit);
		/* An unsearchable directory on the way: hand the walked part
		 * to the DAC-override rescue so a fake-root retry can widen
		 * it. Its components are verified symlink-free except the
		 * denied last one, which the rescue's widen_one stats
		 * NOFOLLOW before any chmod, so widening never follows a link
		 * off the view. */
		if (e == TAWC_EACCES) tawcroot_rescue_note(root_fd, out_suffix);
		if (e < 0) { r.err = e; return r; }
		if (token_hit) {
			int sfd = tawcroot_store_link_fd;
			if (sfd < 0) sfd = tawcroot_linkstore_latent_upgrade();
			if (sfd < 0) { r.err = TAWC_ENOENT; return r; }
			r.base_fd = sfd;
		} else {
			matched = route_through_binds(&r, out_suffix);
		}
	}

	/* THE read-only enforcement point: handlers only declare intent.
	 * Only the final route counts; a store rebase is never RO. The
	 * mutating modes force write intent whatever was declared. */
	int ro = matched ? matched->read_only
			 : (r.base_fd == root_fd && tawcroot_root_ro);
	int write = intent != TAWCROOT_PATH_INTENT_READ ||
		    mode == TAWCROOT_PATH_PARENT_CREATE ||
		    mode == TAWCROOT_PATH_PARENT_REMOVE;
	if (ro && write) {
		r.err = TAWC_EROFS;
		return r;
	}
	r.ro = ro;
	if (dir_marker) r.err = append_dir_slash(out_suffix, out_cap);
	return r;
}
