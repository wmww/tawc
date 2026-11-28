/* One translation pass (path_walk.c) and its symlink walk.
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
 * Reaching an active bind dst stops the walk with success: the caller
 * routes the rest into the bind, and the rootfs's shadowed entries
 * under the mount point play no part. A missing component also stops
 * the walk with success (the syscall reports the kernel's own error).
 * Any other readlink error is returned; on -EACCES `suf` is cut to the
 * prefix whose lookup was denied. -ELOOP past SYMLOOP_MAX (40) links,
 * -ENAMETOOLONG when a splice overflows `cap`.
 *
 * Hardlink emulation (linkstore.h): a `tawcroot:link:<token>` target
 * that is not a symlink object stops the walk with `suf` rewritten to
 * `<token><remainder>` and *token_hit set; the caller rebases it on the
 * store's link/ dirfd. */
long tawcroot_path_resolve_symlinks(int root_fd, char *suf, size_t cap,
				    tawcroot_path_mode mode, int *token_hit);

/* Translate against the current view globals, without the /proc
 * magic-link policy, containment and rescue recording that
 * tawcroot_path_translate adds. `guest_path` must be non-NULL. */
tawcroot_path_result tawcroot_path_walk(const char *guest_path,
				       char *out_suffix, size_t out_cap,
				       tawcroot_path_mode mode,
				       tawcroot_path_intent intent);
