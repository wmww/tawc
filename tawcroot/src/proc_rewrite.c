/* /proc/self/maps rewriter: reverse-translates each mapping's path. */

#include <stddef.h>
#include "errno_neg.h"
#include "io.h"
#include "path.h"
#include "path_scratch.h"
#include "proc_rewrite.h"
#include "tawc_string.h"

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
