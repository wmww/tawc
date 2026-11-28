/* See exec_state_write.h. */

#include <string.h>

#include "exec_state_write.h"

size_t tawcroot_exec_state_estimate_bytes(const char *path,
                                          int argc, const char *const *argv,
                                          const char *const *envp,
                                          const tawcroot_exec_state_extras *ex)
{
	size_t s = sizeof(tawcroot_exec_state_header) + strlen(path) + 1;
	for (int i = 0; i < argc; i++) s += strlen(argv[i]) + 1;
	for (int i = 0; envp[i]; i++) s += strlen(envp[i]) + 1;
	return s + tawcroot_exec_state_extras_bytes(ex);
}

static long append(void *buf, size_t cap, size_t *len, const char *str)
{
	size_t n = strlen(str) + 1;
	if (cap - *len < n) return -28 /* ENOSPC */;
	memcpy((char *)buf + *len, str, n);
	*len += n;
	return 0;
}

long tawcroot_exec_state_write(void *buf, size_t cap, const char *path,
                               int argc, const char *const *argv,
                               const char *const *envp,
                               const tawcroot_exec_state_extras *ex)
{
	size_t len;
	long r = tawcroot_exec_state_begin(buf, cap, &len, path);
	if (r < 0) return r;
	size_t argv_off = len;
	for (int i = 0; i < argc && r == 0; i++)
		r = append(buf, cap, &len, argv[i]);
	size_t envp_off = len;
	uint32_t envc = 0;
	for (; envp[envc] && r == 0; envc++)
		r = append(buf, cap, &len, envp[envc]);
	if (r < 0) return r;
	tawcroot_exec_state_set_args(buf, argv_off, (uint32_t)argc,
	                             envp_off - argv_off, envc, len - envp_off);
	r = tawcroot_exec_state_finish(buf, cap, &len, ex);
	return r < 0 ? r : (long)len;
}
