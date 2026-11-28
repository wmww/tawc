/* Manual symlink resolution.
 *
 * tawcroot never chroots, so the kernel would resolve an in-rootfs
 * symlink's absolute target (`/etc/x -> /etc/passwd`) against the HOST
 * root. The translator therefore walks rootfs-side symlinks itself and
 * splices their targets back in, clamped at the rootfs root, before the
 * kernel sees the path. Paths routed into a bind are left to the kernel:
 * there absolute targets mean host paths by design (Android's
 * /system/lib64/libc.so -> /apex/... depends on it).
 */

#pragma once

#include <stddef.h>

#include "path.h"

/* Resolve symlinks in `suf` (rootfs-relative, no leading '/') in place,
 * readlinking against `root_fd`. Parents are always followed; the leaf
 * only in FOLLOW mode.
 *
 * A missing component stops the walk with success (the syscall then
 * reports the kernel's own error). Any other readlink error is
 * returned. -ELOOP past SYMLOOP_MAX (40) links, -ENAMETOOLONG when a
 * splice overflows `cap`.
 *
 * Hardlink emulation (linkstore.h): a `tawcroot:link:<token>` target
 * that is not a symlink object stops the walk with `suf` rewritten to
 * `<token><remainder>` and *token_hit set; the caller rebases it on the
 * store's link/ dirfd. */
long tawcroot_path_resolve_symlinks(int root_fd, char *suf, size_t cap,
				    tawcroot_path_mode mode, int *token_hit);
