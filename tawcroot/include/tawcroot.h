/* tawcroot's entry point (main.c). See notes/tawcroot/README.md. */

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* _start (arch/<arch>_stub.S) passes argc/argv from the kernel's
 * initial stack. Never returns: it exits or execs. */
void tawcroot_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif
