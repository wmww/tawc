/* exec_state: the request a guest execve hands to the `--exec-child`
 * re-exec, in a memfd (see exec_handler.h).
 *
 * A fixed header, then a string pool: the exec path (offset 0), the
 * final argv (after shebang rewriting) back to back, the envp back to
 * back, then the optional extras. Gaps between them are allowed. argv/envp are regions (offset, byte
 * length, count); readers rebuild pointer arrays by walking the NULs.
 * Writer and reader are the same binary, so there is no back-compat:
 * bump the version on any change.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "identity.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TAWCROOT_EXEC_STATE_MAGIC   0x4358454Cu  /* 'LEXC' */
#define TAWCROOT_EXEC_STATE_VERSION 10
/* Must hold the whole bind and /dev/shm tables (TAWCROOT_MAX_BINDS,
 * TAWCROOT_SHM_MAX; asserted in exec_handler.c). */
#define TAWCROOT_EXEC_STATE_MAX_BINDS 32
#define TAWCROOT_EXEC_STATE_MAX_SHM   64

typedef struct {
	uint32_t magic;
	uint32_t version;
	uint32_t string_bytes;
	uint32_t path_off;
	uint32_t argc;
	uint32_t envc;
	/* argv / envp regions within strings: argc (envc) NUL-terminated
	 * strings back to back. bytes == 0 iff the count is 0. */
	uint32_t argv_off;
	uint32_t argv_bytes;
	uint32_t envp_off;
	uint32_t envp_bytes;
	/* The ELF to load, inherited open (the probe's fd). */
	int32_t  exec_fd;
	/* Per-process state --exec-child re-establishes. Offset 0 means
	 * absent (no rootfs view, no store). */
	uint32_t rootfs_host_off;
	uint32_t store_host_off;   /* hardlink-emulation store */
	uint32_t n_binds;
	uint32_t bind_src_off[TAWCROOT_EXEC_STATE_MAX_BINDS];
	uint32_t bind_dst_off[TAWCROOT_EXEC_STATE_MAX_BINDS];
	uint8_t  bind_ro[TAWCROOT_EXEC_STATE_MAX_BINDS];
	uint32_t root_ro;          /* path.h tawcroot_root_ro */
	/* /dev/shm table; the memfds are non-CLOEXEC, so fd numbers carry
	 * over verbatim. */
	uint32_t n_shm;
	uint32_t shm_name_off[TAWCROOT_EXEC_STATE_MAX_SHM];
	uint32_t shm_fd[TAWCROOT_EXEC_STATE_MAX_SHM];
	/* Virtual identity; absent keeps the root defaults. */
	uint32_t      has_identity;
	tawc_identity identity;
	uint64_t      sigmask;   /* guest blocked mask, SIGSYS = shadow bit */
} tawcroot_exec_state_header;

/* Result of unpacking. Pointers reference the caller's buffer
 * (typically the mmap'd memfd) and are valid as long as it is.
 * argv/envp are regions; tawcroot_exec_state_split builds pointer
 * arrays from them. */
typedef struct {
	const char  *path;
	uint32_t     argc;
	uint32_t     envc;
	const char  *argv_strings;   /* argc strings back to back */
	size_t       argv_bytes;
	const char  *envp_strings;   /* envc strings back to back */
	size_t       envp_bytes;
	int          exec_fd;

	const char  *rootfs_host;       /* may be NULL */
	const char  *store_host;        /* may be NULL */
	uint32_t     n_binds;
	const char  *bind_src[TAWCROOT_EXEC_STATE_MAX_BINDS];
	const char  *bind_dst[TAWCROOT_EXEC_STATE_MAX_BINDS];
	unsigned char bind_ro[TAWCROOT_EXEC_STATE_MAX_BINDS];
	uint32_t     root_ro;
	uint32_t     n_shm;
	const char  *shm_name[TAWCROOT_EXEC_STATE_MAX_SHM];
	int          shm_fd[TAWCROOT_EXEC_STATE_MAX_SHM];
	int           has_identity;
	tawc_identity identity;      /* valid iff has_identity */
	uint64_t      sigmask;
} tawcroot_exec_state;

/* Writer inputs beyond the strings; NULL/0 = absent. */
typedef struct {
	int                exec_fd;
	const char        *rootfs_host;     /* may be NULL */
	const char        *store_host;      /* may be NULL */
	uint32_t           n_binds;
	const char *const *bind_src;        /* size n_binds */
	const char *const *bind_dst;        /* size n_binds */
	const unsigned char *bind_ro;       /* size n_binds; NULL = all RW */
	uint32_t           root_ro;
	uint32_t           n_shm;
	const char *const *shm_name;        /* size n_shm */
	const int         *shm_fd;          /* size n_shm */
	const tawc_identity *identity;      /* may be NULL */
	uint64_t           sigmask;
} tawcroot_exec_state_extras;

/* ---- Writer ----
 *
 * Built in steps over a caller-owned buffer `buf` of `cap` bytes;
 * `*len` is the bytes used so far, header included. begin and finish
 * return 0 or -ENOSPC when `cap` is too small (nothing is written past
 * it). The exec handler instead streams the strings into the memfd
 * (init, set_args and put_extras on a header it writes last).
 *
 *   tawcroot_exec_state_init      empty header
 *   tawcroot_exec_state_begin     header + path
 *   (append argc strings, then envc strings, at buf + *len)
 *   tawcroot_exec_state_set_args  record them
 *   tawcroot_exec_state_finish    extras; sets string_bytes
 */
void tawcroot_exec_state_init(tawcroot_exec_state_header *h);
long tawcroot_exec_state_begin(void *buf, size_t cap, size_t *len,
                               const char *path);
/* argv is the argc strings at [argv_off, argv_off+argv_bytes) and envp
 * the envc strings right after (offsets from the start of `buf`). */
void tawcroot_exec_state_set_args(void *buf, size_t argv_off,
                                  uint32_t argc, size_t argv_bytes,
                                  uint32_t envc, size_t envp_bytes);
long tawcroot_exec_state_finish(void *buf, size_t cap, size_t *len,
                                const tawcroot_exec_state_extras *extras);

/* finish for a streaming writer: `emit` appends each extras string
 * (n bytes, NUL included) at *len, which this advances; the header
 * is filled in place. Returns 0, emit's error, or finish's checks. */
typedef long (*tawcroot_exec_state_emit)(void *ctx, const char *s,
                                         size_t n);
long tawcroot_exec_state_put_extras(tawcroot_exec_state_header *h,
                                    size_t *len,
                                    const tawcroot_exec_state_extras *extras,
                                    tawcroot_exec_state_emit emit,
                                    void *ctx);

/* Bytes tawcroot_exec_state_finish appends for `extras`. */
size_t tawcroot_exec_state_extras_bytes(const tawcroot_exec_state_extras *extras);

/* ---- Reader (--exec-child side) ----
 *
 * Parse a serialized exec_state out of `buf` (the mmap'd memfd
 * contents). Returns 0, or -EINVAL on bad magic / version / sizes /
 * offsets, a region not ending in NUL, or a count that doesn't match
 * the region's NULs. */
long tawcroot_exec_state_read(const void *buf, size_t buf_size,
                              tawcroot_exec_state *out);

/* Fill ptrs[0..n) with the n NUL-terminated strings at `region` and
 * set ptrs[n] = NULL. `region` must hold n strings (as validated by
 * the reader). */
void tawcroot_exec_state_split(const char *region, uint32_t n,
                               const char **ptrs);

#ifdef __cplusplus
}
#endif
