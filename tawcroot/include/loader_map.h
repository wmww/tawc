/* ELF header reads + PT_LOAD mapper: turns a parsed
 * `tawc_loader_image` into real mappings with raw mmap/mprotect/pread.
 * Hosted tests run it against real binaries through the raw-syscall
 * shim.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "loader_elf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Linux PROT_* — matches uapi values. */
#define TAWC_MM_PROT_NONE   0x0
#define TAWC_MM_PROT_READ   0x1
#define TAWC_MM_PROT_WRITE  0x2
#define TAWC_MM_PROT_EXEC   0x4

/* Linux MAP_* — matches uapi values. */
#define TAWC_MM_MAP_PRIVATE          0x02
#define TAWC_MM_MAP_FIXED            0x10
#define TAWC_MM_MAP_ANON             0x20
#define TAWC_MM_MAP_FIXED_NOREPLACE  0x100000

/* mmap return values >= -4095 are -errno. */
static inline int tawc_loader_mmap_is_err(uintptr_t v)
{ return v >= (uintptr_t)-4095; }

static inline long tawc_loader_mmap_errno(uintptr_t v)
{ return (long)(intptr_t)v; }

/* Where tawc_loader_map put the image. `entry` and `phdr_addr` are
 * absolute; `base` is the load bias (0 for ET_EXEC). */
struct tawc_loader_placement {
	uintptr_t base;
	uintptr_t entry;       /* absolute jump target */
	uintptr_t phdr_addr;   /* in-memory program-header table (AT_PHDR) */
	uint16_t  phnum;       /* AT_PHNUM */
	uint16_t  phentsize;   /* AT_PHENT */
};

/* Largest program-header table tawc_loader_read_image accepts. */
#define TAWC_LOADER_PHDR_MAX 4096

/* Read and parse `fd`'s ELF and program headers into `img`; `pbuf`
 * holds TAWC_LOADER_PHDR_MAX bytes. 0 or -errno (-EINVAL / -ENOEXEC /
 * -E2BIG from the parser, -EINVAL for short reads). */
long tawc_loader_read_image(int fd, size_t page_size, void *pbuf,
                            struct tawc_loader_image *img);

/* Map every PT_LOAD of `img` from `fd`. ET_EXEC segments go at their
 * absolute p_vaddr with MAP_FIXED_NOREPLACE, failing on overlap;
 * ET_DYN gets one PROT_NONE reservation of `addr_max` bytes wherever
 * the kernel puts it, then each segment MAP_FIXED inside it, so no
 * other thread can race into the gaps. On failure partial mappings
 * remain (the loader treats that as fatal). */
long tawc_loader_map(const struct tawc_loader_image *img, int fd,
                     struct tawc_loader_placement *out);

/* Read PT_INTERP (the ld.so path) from `fd` into `out_path`. 0, or
 * -ENOENT for a static binary, -ENOEXEC for a malformed or over-long
 * one, -errno on I/O failure. */
long tawc_loader_read_interp(int fd, const struct tawc_loader_image *img,
                             char *out_path, size_t out_cap);

#ifdef __cplusplus
}
#endif
