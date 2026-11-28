/* In-process exec: `--exec-child <fd>` reads the exec_state the exec
 * handler wrote, re-establishes the supervisor, maps the guest ELF
 * (and its ld.so), builds its initial stack and jumps. Never returns.
 *
 * Failures after the handler's checks can only come from a file that
 * changed underneath, or a broken state; they exit_group with:
 *
 *   61   ELF / program headers unreadable or invalid
 *   63   guest is for another machine
 *   64   PT_INTERP unreadable
 *   65   open ld.so failed
 *   66   ld.so headers unreadable or invalid
 *   67   ld.so isn't a plain ET_DYN for this machine
 *   68   guest binary mmap failed
 *   69   ld.so mmap failed
 *   70   stack region mmap / guard-page mprotect failed
 *   71   getrandom for AT_RANDOM failed
 *   72   stack synth failed
 *   73   no usable AT_PHDR address
 *   80   state fd size lookup failed or state too small
 *   81   mmap of the state fd failed
 *   82   exec_state invalid (magic / version / sizes)
 *   83   argv/envp pointer array allocation failed
 */

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Record this incarnation's kernel auxv (the AT_NULL-terminated pairs
 * past envp on the initial stack, which must stay mapped) for the
 * guest stack, and its AT_PAGESZ: a 16 KiB-page kernel rejects
 * 4 KiB-aligned file mmaps. Once per incarnation, before any exec. */
void tawcroot_loader_set_host_auxv(const void *auxv);

/* AT_PAGESZ as recorded above (4096 until then). */
size_t tawcroot_host_page_size(void);

__attribute__((noreturn))
void tawcroot_loader_exec_child(int state_fd);

#ifdef __cplusplus
}
#endif
