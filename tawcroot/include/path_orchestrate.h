/* One translation pass (path_orchestrate.c), shared by
 * tawcroot_path_translate's own-root rewrite loop. */

#pragma once

#include <stddef.h>

#include "path.h"

/* Memoized well-known symlink: `src` (rootfs-relative) is replaced by
 * the root-anchored `target`, which may hold '.'/'..' components. */
struct tawcroot_symlink_memo {
	char   src[32];
	size_t src_len;
	char   target[256];
	size_t target_len;
};

extern struct tawcroot_symlink_memo tawcroot_memos[];
extern size_t                       tawcroot_n_memos;

/* Translate against the current view globals, without the /proc
 * magic-link policy, containment and rescue recording that
 * tawcroot_path_translate adds. `guest_path` must be non-NULL. */
tawcroot_path_result tawcroot_path_walk(const char *guest_path,
				       char *out_suffix, size_t out_cap,
				       tawcroot_path_mode mode,
				       tawcroot_path_intent intent);
