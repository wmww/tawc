/* /proc/self/maps reverse-translation.
 *
 * The kernel's maps file lists each mapping by its HOST path. The maps
 * shadow (proc_shadow.c) reads it and rewrites every path through
 * tawcroot_host_path_to_guest_abs, so the guest sees its own view.
 */

#pragma once

#include <stddef.h>

/* Rewrite a `/proc/self/maps` buffer line by line. The path field
 * (everything after the inode column) is reverse-translated when it is
 * in view, and emitted verbatim otherwise (bracketed pseudo-paths,
 * anonymous mappings, host paths outside the view). A " (deleted)" tag
 * is re-attached after the translated path. A final line without '\n'
 * is rewritten like any other.
 *
 * Returns the bytes written, or -ENOSPC if `out` is too small. The
 * output is not NUL-terminated. */
long tawcroot_proc_maps_rewrite(const char *in, size_t in_len,
				char *out, size_t out_cap);
