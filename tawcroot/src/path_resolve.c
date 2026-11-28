/* Manual symlink resolution against the rootfs fd; see path_resolve.h.
 *
 * Walk the suffix left to right, readlinking each prefix (the leaf too
 * in FOLLOW mode). A symlink's target is spliced in, the path re-folded
 * so its `..`/`.` collapse, and the walk restarts. Scratch buffers come
 * from path_scratch.c: this runs on the guest's signal stack. */

#include <stddef.h>

#include "errno_neg.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_resolve.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "sysnr.h"
#include "tawc_string.h"

/* Linux's SYMLOOP_MAX is 40. Match it so an in-rootfs chain of
 * symlinks fails identically to a no-tawcroot equivalent. */
#define TAWC_SYMLOOP_MAX 40

/* Splice a symlink target into `suf` at component [comp_start..comp_end).
 *
 * Output is written to `tmp` with a leading '/' so the caller can pass
 * it straight to `tawcroot_path_fold_absolute`. Two cases:
 *
 *   - Absolute target (target[0] == '/'): replaces the entire prefix
 *     up through comp_end. Path becomes "/<target><remainder>".
 *
 *   - Relative target: keeps the prefix up to comp_start, replaces the
 *     component, keeps the remainder. Path becomes
 *     "/<prefix>/<target><remainder>".
 *
 * Returns 0 on success, -ENAMETOOLONG on overflow.
 */
static long splice_target(const char *suf, size_t suf_len,
			  size_t comp_start, size_t comp_end,
			  const char *target, size_t target_len,
			  char *tmp, size_t tmp_cap)
{
	if (tmp_cap < 2) return TAWC_ENAMETOOLONG;

	size_t ti = 0;
	int    absolute = (target_len > 0 && target[0] == '/');

	tmp[ti++] = '/';

	if (!absolute) {
		/* Keep the prefix up to (but not including) the component
		 * being replaced. Strip any trailing '/' so we don't double
		 * up below. */
		size_t copy_len = comp_start;
		while (copy_len > 0 && suf[copy_len - 1] == '/') copy_len--;
		for (size_t k = 0; k < copy_len; k++) {
			if (ti >= tmp_cap - 1) return TAWC_ENAMETOOLONG;
			tmp[ti++] = suf[k];
		}
		if (ti > 1) {
			if (ti >= tmp_cap - 1) return TAWC_ENAMETOOLONG;
			tmp[ti++] = '/';
		}
	}

	/* Append target. For an absolute target, skip the leading '/'
	 * since the loop above already wrote one. */
	size_t target_off = absolute ? 1 : 0;
	while (target_off < target_len && target[target_off] == '/') target_off++;
	for (size_t k = target_off; k < target_len; k++) {
		if (ti >= tmp_cap - 1) return TAWC_ENAMETOOLONG;
		tmp[ti++] = target[k];
	}

	/* Append remainder of suf from comp_end. Insert a '/' separator
	 * if the remainder doesn't already start with one. */
	if (comp_end < suf_len) {
		if (suf[comp_end] != '/') {
			if (ti >= tmp_cap - 1) return TAWC_ENAMETOOLONG;
			tmp[ti++] = '/';
		}
		for (size_t k = comp_end; k < suf_len; k++) {
			if (ti >= tmp_cap - 1) return TAWC_ENAMETOOLONG;
			tmp[ti++] = suf[k];
		}
	}

	tmp[ti] = 0;
	return 0;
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

long tawcroot_path_resolve_symlinks(int root_fd, char *suf, size_t cap,
				    tawcroot_path_mode mode, int *token_hit)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *target = scratch->buf[0];
	char *tmp    = scratch->buf[1];
	int   hops   = 0;
	size_t i     = 0;

	for (;;) {
		size_t len = tawc_strlen(suf);
		while (i < len && suf[i] == '/') i++;
		if (i >= len) return 0;
		size_t start = i;
		while (i < len && suf[i] != '/') i++;
		size_t end = i;
		/* NOFOLLOW / PARENT_*: the syscall takes the leaf as-is. */
		if (end >= len && mode != TAWCROOT_PATH_FOLLOW) return 0;

		char saved = suf[end];
		suf[end] = 0;
		/* Full buffer: a return of exactly its size means truncated. */
		long n = TAWC_RAW(TAWC_SYS_readlinkat, root_fd, (long)suf,
				  (long)target, TAWCROOT_PATH_SCRATCH_SIZE, 0, 0);
		suf[end] = saved;

		if (n == TAWC_EINVAL) continue;      /* not a symlink */
		if (n == TAWC_ENOENT) return 0;      /* the syscall reports it */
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
		i = 0;
	}
}
