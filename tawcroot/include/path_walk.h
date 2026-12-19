/* One translation pass (path_walk.c) and its path helpers.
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

#define TAWC_SYMLOOP_MAX 40   /* the kernel's MAXSYMLINKS */

/* Offset of the first `..` component of `path`, or -1. */
long tawcroot_path_find_dotdot(const char *path);

/* Translate against the current view globals, without the /proc
 * magic-link policy, containment and rescue recording that
 * tawcroot_path_translate adds. `guest_path` must be non-NULL.
 *
 * A result routed into a bind may still hold `..` (never first): what
 * precedes it may be a link only the kernel can resolve there. That
 * route is not final, and skipped the RO check; the caller resolves the
 * `..` and walks again. */
tawcroot_path_result tawcroot_path_walk(const char *guest_path,
				       char *out_suffix, size_t out_cap,
				       tawcroot_path_mode mode,
				       tawcroot_path_intent intent);
