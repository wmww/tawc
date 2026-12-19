/* The guest's hostname: /etc/hostname, as a real init would have set it.
 * Android's kernel name is always "localhost" and we can't sethostname. */

#pragma once

#include <stddef.h>

/* __NEW_UTS_LEN + 1. */
#define TAWC_UTS_FIELD 65

/* First non-comment line of `text[0..n)`, blanks trimmed, into `out`.
 * Returns its length, or 0 when there is none or it isn't a plausible
 * hostname (1..64 of [A-Za-z0-9._-]). */
size_t tawcroot_hostname_parse(const char *text, size_t n,
			       char out[TAWC_UTS_FIELD]);

/* The guest's hostname, NUL-terminated: /etc/hostname, read on every
 * call so edits apply at once, else the kernel's. 0 or -errno. */
long tawcroot_hostname_get(char out[TAWC_UTS_FIELD]);

void tawcroot_uts_register(void);
