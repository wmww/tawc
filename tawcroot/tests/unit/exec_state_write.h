/* One-shot exec_state writer for tests, built on the production
 * begin / set_args / finish steps. */

#pragma once

#include "exec_state.h"

/* Bytes tawcroot_exec_state_write needs. */
size_t tawcroot_exec_state_estimate_bytes(const char *path,
                                          int argc, const char *const *argv,
                                          const char *const *envp,
                                          const tawcroot_exec_state_extras *ex);

/* argv/envp NULL-terminated. Returns the bytes written or -errno. */
long tawcroot_exec_state_write(void *buf, size_t cap, const char *path,
                               int argc, const char *const *argv,
                               const char *const *envp,
                               const tawcroot_exec_state_extras *ex);
