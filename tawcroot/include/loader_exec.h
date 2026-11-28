/* In-process exec driver: opens a guest binary, parses it,
 * (recursively for ld.so), maps everything, builds an initial stack,
 * and jumps. Never returns on success.
 *
 * Entry points: the production `-r ROOTFS -- CMD` initial exec, the
 * SIGSYS-handler-triggered `--exec-child <fd>` re-exec (guest
 * execve(2) re-routing), and the testhost-only `--exec <path>`
 * diagnostic mode.
 *
 * On any failure we exit_group with a small numeric status (60..83
 * range) so callers can distinguish "loader failed" from "guest ran
 * and exited N" without conflating exit codes.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "exec_state.h"
#include "loader_elf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Read the first TAWC_SHEBANG_BUF bytes of `fd` into `line` and
 * tawc_shebang_parse them. */
long tawcroot_shebang_read(int fd, char *line, const char **interp,
                           const char **arg);

/* Record this incarnation's kernel auxv (the AT_NULL-terminated pairs
 * past envp on the initial stack, which must stay mapped) for the
 * guest stack, and its AT_PAGESZ: a 16 KiB-page kernel rejects
 * 4 KiB-aligned file mmaps. Once per incarnation, before any exec. */
void tawcroot_loader_set_host_auxv(const void *auxv);

/* AT_PAGESZ as recorded above (4096 until then). */
size_t tawcroot_host_page_size(void);

/* Arguments to forward to the guest as argv/envp. Passed directly to
 * the stack synthesizer.  `argv[argc]` must be NULL; `envp` must be
 * NULL-terminated. */
struct tawc_loader_exec_args {
	const char  *guest_path;       /* host-fs absolute path to guest */
	int          argc;
	const char *const *argv;        /* size argc + 1 (NULL term) */
	const char *const *envp;        /* NULL-terminated */
	const char  *platform;         /* AT_PLATFORM (e.g. "x86_64") */
};

/* Open + load + jump. Never returns on success (guest takes over).
 * On failure, calls tawc_exit_group(60..79) directly:
 *
 *   60   open guest failed
 *   61   ELF / program headers unreadable or invalid
 *   63   guest is not ET_EXEC or ET_DYN
 *   64   PT_INTERP path read failed
 *   65   open ld.so failed
 *   66   ld.so ehdr/phdrs parse failed
 *   67   ld.so isn't ET_DYN, has its own PT_INTERP, etc
 *   68   guest binary mmap failed
 *   69   ld.so mmap failed
 *   70   stack region mmap / guard-page mprotect failed
 *   71   getrandom for AT_RANDOM failed
 *   72   stack synth failed
 *   73   no usable AT_PHDR address (no PT_PHDR, phdrs outside the
 *        first PT_LOAD)
 *   74   effective-argv array allocation failed
 *   75   shebang resolve failed (depth limit, unreadable interpreter,
 *        malformed #! line)
 *
 * Caller-distinguishable from guest exit codes (which are typically
 * 0..127). The 60..79 range is reserved for loader-driver self-failure.
 */
__attribute__((noreturn))
void tawcroot_loader_exec(const struct tawc_loader_exec_args *args);

/* `--exec-child <fd>` mode driver: read a serialized exec_state from
 * `state_fd` (which must be open and readable, typically a memfd) and
 * call `tawcroot_loader_exec` with the parsed args. Never returns on
 * success.
 *
 * Failure exit codes (disjoint from `tawcroot_loader_exec`'s 60..79):
 *
 *   80   state_fd size lookup (lseek) failed or state too small
 *   81   mmap of state_fd failed
 *   82   exec_state header invalid (magic / version / sizes)
 *   83   argv/envp pointer array allocation failed
 */
__attribute__((noreturn))
void tawcroot_loader_exec_child(int state_fd, const char *platform);

#ifdef __cplusplus
}
#endif
