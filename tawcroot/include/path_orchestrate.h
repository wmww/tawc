/* One translation pass (path_orchestrate.c), shared by
 * tawcroot_path_translate's own-root rewrite loop. */

#pragma once

#include <stddef.h>

#include "path.h"

/* Translate against the current view globals, without the /proc
 * magic-link policy, containment and rescue recording that
 * tawcroot_path_translate adds. `guest_path` must be non-NULL. */
tawcroot_path_result tawcroot_path_walk(const char *guest_path,
				       char *out_suffix, size_t out_cap,
				       tawcroot_path_mode mode,
				       tawcroot_path_intent intent);
