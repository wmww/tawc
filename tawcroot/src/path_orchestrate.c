/* One translation pass: fold → bind → memo → bind → resolver → bind,
 * then the central RO check. Binds come first: they replace a subtree
 * of the guest view, so neither a rootfs-side memo nor the rootfs
 * resolver may steer a path that a bind owns. */

#include <stddef.h>
#include <stdint.h>

#include "errno_neg.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_orchestrate.h"
#include "path_resolve.h"
#include "path_scratch.h"
#include "tawc_string.h"

/* Apply memoization to a folded suffix in place. Returns 1 if the
 * suffix changed (caller may want to re-fold), 0 otherwise.
 *
 * Mode-aware: when the memoized symlink IS the final component of the
 * input (i.e. suf == src exactly, no trailing path), we only rewrite
 * for FOLLOW mode. Under NOFOLLOW / PARENT_CREATE / PARENT_REMOVE the
 * symlink itself is the operation target (lstat'ing it, readlink'ing
 * it, removing it, etc.) and rewriting would silently change which
 * inode the syscall hits. A skipped sole-component match `continue`s
 * (rather than returning) so a later memo entry whose `src` happens
 * to also be a path-prefix can still apply — the memo array does not
 * guarantee unique srcs across entries. */
static int apply_memo(char *suf, size_t cap, tawcroot_path_mode mode,
		      const struct tawcroot_symlink_memo *memos, size_t n_memos)
{
	size_t suf_len = tawc_strlen(suf);
	for (size_t i = 0; i < n_memos; i++) {
		const struct tawcroot_symlink_memo *m = &memos[i];
		if (m->src_len > suf_len) continue;
		if (memcmp(suf, m->src, m->src_len) != 0) continue;
		if (suf_len > m->src_len && suf[m->src_len] != '/') continue;
		if (suf_len == m->src_len && mode != TAWCROOT_PATH_FOLLOW) {
			continue;
		}
		size_t after_src_len = suf_len - m->src_len;
		size_t need = m->target_len + after_src_len + 1;
		/* Doesn't fit: skip this entry (same reasoning as the
		 * sole-component skip above — a later entry may still
		 * apply). */
		if (need > cap) continue;

		/* Shift the trailing remainder (including the terminating
		 * NUL) into its new position. Direction of copy matters:
		 * when target_len > src_len we're growing the prefix and
		 * the destination range overlaps the source from the right
		 * — copy right-to-left. When target_len < src_len we're
		 * shrinking and the destination overlaps from the left —
		 * copy left-to-right. The previous unconditional
		 * right-to-left form would (in the shrink case) read from
		 * positions it had already overwritten, truncating the
		 * path at `target_len` — e.g. memoizing /usr/sbin (-> bin)
		 * over /usr/sbin/bash silently dropped "/bash". */
		if (m->target_len > m->src_len) {
			for (size_t k = 0; k <= after_src_len; k++) {
				suf[m->target_len + after_src_len - k] =
					suf[m->src_len   + after_src_len - k];
			}
		} else if (m->target_len < m->src_len) {
			for (size_t k = 0; k <= after_src_len; k++) {
				suf[m->target_len + k] = suf[m->src_len + k];
			}
		}
		for (size_t k = 0; k < m->target_len; k++) suf[k] = m->target[k];
		return 1;
	}
	return 0;
}

/* Re-route the folded suffix through a bind if it matches the longest
 * `dst` prefix. The folded suffix has NO leading '/'. The bind dst is
 * stored the same way. Match condition:
 *   suffix == dst                    (exact)        OR
 *   suffix starts with dst + '/'    (prefix component boundary)
 * Without the boundary check, "/system_ext" would be matched by a
 * bind with dst "system" (would be misrouted). Returns the matched
 * bind (for the RO check at the end of the orchestration), or NULL. */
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

	/* Rewrite: base_fd = best->src_fd, suffix = bytes after best->dst
	 * (skipping any leading '/'). */
	r->base_fd = best->src_fd;
	size_t k = best->dst_len;
	while (suf[k] == '/') k++;
	size_t j = 0;
	while (suf[k]) suf[j++] = suf[k++];
	suf[j] = 0;
	return best;
}

/* Kernel trailing-slash semantics (fs/namei.c lookup_last /
 * open_last_lookups): bytes after the final component — trailing '/'
 * runs and '/.' components — force LOOKUP_FOLLOW | LOOKUP_DIRECTORY
 * on the last step, even under O_NOFOLLOW / AT_SYMLINK_NOFOLLOW. The
 * lexical fold erases those bytes, so detect them on the raw guest
 * string and re-attach the meaning in two places: resolve the leaf
 * symlink in-handler even in NOFOLLOW mode (the kernel-side follow
 * must not chase an unclamped rootfs-absolute target), and re-append
 * one '/' to the final suffix so the kernel enforces the directory
 * requirement with its native errno shapes. PARENT modes keep the
 * leaf verbatim — the kernel does NOT follow the leaf for
 * unlink/mkdir/rename even with a trailing slash; the appended '/'
 * alone reproduces their ENOTDIR/EEXIST/EISDIR behavior.
 *
 * A trailing `..` component is NOT a marker: it folds away lexically
 * (see the `..`-after-symlink divergence in notes/tawcroot/status.md
 * §"Accepted syscall-fidelity divergences"). */
static int has_trailing_dir_marker(const char *p)
{
	size_t n = 0;
	while (p[n]) n++;
	int marker = 0;
	for (;;) {
		if (n > 1 && p[n - 1] == '/') { marker = 1; n--; continue; }
		if (n > 1 && p[n - 1] == '.' && p[n - 2] == '/') {
			marker = 1;
			n--;
			continue;
		}
		break;
	}
	return marker;
}

/* Re-append the directory-requirement slash to a folded suffix. An
 * empty suffix is the rootfs root or a bind dst — already a directory
 * fd, the is_root contract needs the suffix to stay empty. */
static long append_dir_slash(char *suf, size_t cap)
{
	size_t n = tawc_strlen(suf);
	if (n == 0) return 0;
	if (n + 2 > cap) return TAWC_ENAMETOOLONG;
	suf[n]     = '/';
	suf[n + 1] = 0;
	return 0;
}

/* Build the joined absolute path "<cwd_abs>/<rel>" into `out`. Both
 * inputs are NUL-terminated; `cwd_abs` must start with '/'. Returns 0
 * on success, -ENAMETOOLONG on overflow. The result may contain
 * "//" runs if cwd_abs == "/" — the absolute fold collapses those. */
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
		for (int hop = 0; hop < 8; hop++) {
			if (!apply_memo(out_suffix, out_cap, walk_mode,
					tawcroot_memos, tawcroot_n_memos)) break;
			char *tmp = scratch->buf[2];
			size_t i = 0;
			e = tawc_str_append(tmp, TAWCROOT_PATH_SCRATCH_SIZE,
					    &i, "/");
			if (!e) e = tawc_str_append(tmp, TAWCROOT_PATH_SCRATCH_SIZE,
						    &i, out_suffix);
			if (!e) e = tawcroot_path_fold_absolute(tmp, out_suffix,
								out_cap);
			if (e < 0) { r.err = e; return r; }
		}
		matched = route_through_binds(&r, out_suffix);
	}
	if (!matched) {
		int token_hit = 0;
		e = tawcroot_path_resolve_symlinks(root_fd, out_suffix, out_cap,
						   walk_mode, &token_hit);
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
