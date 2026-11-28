/* Guest execve / execveat.
 *
 * A real exec would reset our SIGSYS handler while the inherited
 * seccomp filter keeps trapping, so the new program would die on its
 * first trapped syscall. Instead the handler validates the target
 * like execve(2) (same errnos, same argv/envp limits), serializes the
 * request into a memfd (exec_state.h) and execveats tawcroot itself
 * as `--exec-child <fd>`, which re-installs the handler and loads the
 * guest in-process (loader_exec.h).
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Install the execve/execveat handlers. Called from
 * tawcroot_dispatch_init. */
void tawcroot_exec_register(void);

/* The same exec outside the SIGSYS path (the top-level CMD, testhost
 * --exec-via-handler), with argv/envp in our own memory. Returns only
 * on failure, with -errno. */
long tawcroot_exec_handler_perform(const char *path,
                                   const char *const *argv,
                                   const char *const *envp);

#ifdef __cplusplus
}
#endif
