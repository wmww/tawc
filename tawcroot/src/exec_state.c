/* exec_state writer + reader. See include/exec_state.h. Pure: no
 * syscalls. */

#include <stddef.h>
#include <stdint.h>

#include "errno_neg.h"
#include "exec_state.h"
#include "tawc_string.h"

#define HDR sizeof(tawcroot_exec_state_header)

/* Optional strings use offset 0 as "absent": the path is always the
 * first string, at offset 0, so no other string can sit there. */

static size_t opt_len(const char *s)
{ return s ? strlen(s) + 1 : 0; }

size_t tawcroot_exec_state_extras_bytes(const tawcroot_exec_state_extras *ex)
{
	if (!ex) return 0;
	size_t s = opt_len(ex->rootfs_host) + opt_len(ex->store_host);
	for (uint32_t i = 0; i < ex->n_binds; i++)
		s += opt_len(ex->bind_src[i]) + opt_len(ex->bind_dst[i]);
	for (uint32_t i = 0; i < ex->n_shm; i++)
		s += opt_len(ex->shm_name[i]);
	return s;
}

void tawcroot_exec_state_init(tawcroot_exec_state_header *h)
{
	memset(h, 0, sizeof *h);
	h->magic   = TAWCROOT_EXEC_STATE_MAGIC;
	h->version = TAWCROOT_EXEC_STATE_VERSION;
	h->exec_fd = -1;
}

long tawcroot_exec_state_begin(void *buf, size_t cap, size_t *len,
                               const char *path)
{
	if (!buf || !path) return TAWC_EINVAL;
	if (cap < HDR) return TAWC_ENOSPC;
	tawcroot_exec_state_init((tawcroot_exec_state_header *)buf);
	size_t n = strlen(path) + 1;
	if (cap - HDR < n) return TAWC_ENOSPC;
	memcpy((uint8_t *)buf + HDR, path, n);
	*len = HDR + n;
	return 0;
}

void tawcroot_exec_state_set_args(void *buf, size_t argv_off,
                                  uint32_t argc, size_t argv_bytes,
                                  uint32_t envc, size_t envp_bytes)
{
	tawcroot_exec_state_header *h = (tawcroot_exec_state_header *)buf;
	h->argc          = argc;
	h->envc          = envc;
	h->argv_off      = (uint32_t)(argv_off - HDR);
	h->argv_bytes    = (uint32_t)argv_bytes;
	h->envp_off      = (uint32_t)(argv_off + argv_bytes - HDR);
	h->envp_bytes    = (uint32_t)envp_bytes;
}

/* Emit an optional string; returns its strings-relative offset, or 0
 * (absent) for NULL. */
static long emit_opt(tawcroot_exec_state_emit emit, void *ctx,
                     size_t *len, const char *str, uint32_t *at)
{
	*at = 0;
	if (!str) return 0;
	size_t n = strlen(str) + 1;
	long r = emit(ctx, str, n);
	if (r < 0) return r;
	*at = (uint32_t)(*len - HDR);
	*len += n;
	return 0;
}

long tawcroot_exec_state_put_extras(tawcroot_exec_state_header *h,
                                    size_t *len,
                                    const tawcroot_exec_state_extras *ex,
                                    tawcroot_exec_state_emit emit,
                                    void *ctx)
{
	if (ex && ex->n_binds > TAWCROOT_EXEC_STATE_MAX_BINDS) return TAWC_E2BIG;
	if (ex && ex->n_shm   > TAWCROOT_EXEC_STATE_MAX_SHM)   return TAWC_E2BIG;
	/* Bind and shm strings are required (the reader has no absent
	 * sentinel for them); reject NULL rather than alias the path. */
	if (ex) {
		for (uint32_t i = 0; i < ex->n_binds; i++)
			if (!ex->bind_src[i] || !ex->bind_dst[i]) return TAWC_EINVAL;
		for (uint32_t i = 0; i < ex->n_shm; i++)
			if (!ex->shm_name[i]) return TAWC_EINVAL;
	}
	long r = 0;
	h->exec_fd = -1;
	if (ex) {
		h->exec_fd = ex->exec_fd;
		r = emit_opt(emit, ctx, len, ex->rootfs_host,
		             &h->rootfs_host_off);
		if (!r) r = emit_opt(emit, ctx, len, ex->store_host,
		                     &h->store_host_off);
		h->n_binds = ex->n_binds;
		for (uint32_t i = 0; i < ex->n_binds && !r; i++) {
			r = emit_opt(emit, ctx, len, ex->bind_src[i],
			             &h->bind_src_off[i]);
			if (!r) r = emit_opt(emit, ctx, len, ex->bind_dst[i],
			                     &h->bind_dst_off[i]);
			h->bind_ro[i] = ex->bind_ro ? ex->bind_ro[i] : 0;
		}
		h->root_ro = ex->root_ro ? 1 : 0;
		h->n_shm = ex->n_shm;
		for (uint32_t i = 0; i < ex->n_shm && !r; i++) {
			r = emit_opt(emit, ctx, len, ex->shm_name[i],
			             &h->shm_name_off[i]);
			h->shm_fd[i] = (uint32_t)ex->shm_fd[i];
		}
		if (ex->identity) {
			h->has_identity = 1;
			h->identity     = *ex->identity;
		}
		h->sigmask = ex->sigmask;
	}
	if (r < 0) return r;
	h->string_bytes = (uint32_t)(*len - HDR);
	return 0;
}

struct buf_emit { uint8_t *at; };

static long buf_emit(void *ctx, const char *s, size_t n)
{
	struct buf_emit *b = (struct buf_emit *)ctx;
	memcpy(b->at, s, n);
	b->at += n;
	return 0;
}

long tawcroot_exec_state_finish(void *buf, size_t cap, size_t *len,
                                const tawcroot_exec_state_extras *ex)
{
	size_t need = tawcroot_exec_state_extras_bytes(ex);
	if (*len > cap || cap - *len < need) return TAWC_ENOSPC;
	struct buf_emit b = { (uint8_t *)buf + *len };
	return tawcroot_exec_state_put_extras(
		(tawcroot_exec_state_header *)buf, len, ex, buf_emit, &b);
}

/* Region [off, off+bytes) within `n_strings` bytes must hold exactly
 * `count` NUL-terminated strings. */
static int region_ok(const char *strings, uint32_t n_strings,
                     uint32_t off, uint32_t bytes, uint32_t count)
{
	if (off > n_strings || bytes > n_strings - off) return 0;
	if (bytes == 0) return count == 0;
	const char *p = strings + off;
	if (p[bytes - 1] != 0) return 0;
	uint32_t nuls = 0;
	for (uint32_t i = 0; i < bytes; i++) nuls += p[i] == 0;
	return nuls == count;
}

/* A NUL-terminated string starts at `off`. */
static int str_ok(const char *strings, uint32_t n_strings, uint32_t off)
{
	if (off >= n_strings) return 0;
	const char *p = strings + off, *end = strings + n_strings;
	while (p < end && *p) p++;
	return p < end;
}

long tawcroot_exec_state_read(const void *buf, size_t buf_size,
                              tawcroot_exec_state *out)
{
	if (!buf || !out) return TAWC_EINVAL;
	if (buf_size < HDR) return TAWC_EINVAL;

	const tawcroot_exec_state_header *h =
	    (const tawcroot_exec_state_header *)buf;
	if (h->magic != TAWCROOT_EXEC_STATE_MAGIC) return TAWC_EINVAL;
	if (h->version != TAWCROOT_EXEC_STATE_VERSION) return TAWC_EINVAL;
	if (h->n_binds > TAWCROOT_EXEC_STATE_MAX_BINDS) return TAWC_EINVAL;
	if (h->n_shm   > TAWCROOT_EXEC_STATE_MAX_SHM)   return TAWC_EINVAL;
	if (buf_size - HDR < h->string_bytes) return TAWC_EINVAL;
	if (h->has_identity && h->identity.ngroups > TAWC_IDENTITY_NGROUPS)
		return TAWC_EINVAL;

	const char *strings = (const char *)buf + HDR;
	uint32_t n = h->string_bytes;

	#define REQ(off) do { if (!str_ok(strings, n, (off))) return TAWC_EINVAL; } while (0)
	#define OPT(off) do { if ((off) != 0) REQ(off); } while (0)
	if (h->path_off != 0) return TAWC_EINVAL;
	REQ(h->path_off);
	if (!region_ok(strings, n, h->argv_off, h->argv_bytes, h->argc) ||
	    !region_ok(strings, n, h->envp_off, h->envp_bytes, h->envc))
		return TAWC_EINVAL;
	OPT(h->rootfs_host_off);
	OPT(h->store_host_off);
	for (uint32_t i = 0; i < h->n_binds; i++) {
		REQ(h->bind_src_off[i]);
		REQ(h->bind_dst_off[i]);
	}
	for (uint32_t i = 0; i < h->n_shm; i++) REQ(h->shm_name_off[i]);
	#undef REQ
	#undef OPT

	out->path          = strings + h->path_off;
	out->argc          = h->argc;
	out->envc          = h->envc;
	out->argv_strings  = strings + h->argv_off;
	out->argv_bytes    = h->argv_bytes;
	out->envp_strings  = strings + h->envp_off;
	out->envp_bytes    = h->envp_bytes;
	out->exec_fd       = h->exec_fd;

	#define OPTSTR(off) ((off) ? strings + (off) : (const char *)0)
	out->rootfs_host = OPTSTR(h->rootfs_host_off);
	out->store_host  = OPTSTR(h->store_host_off);
	out->n_binds     = h->n_binds;
	for (uint32_t i = 0; i < h->n_binds; i++) {
		out->bind_src[i] = strings + h->bind_src_off[i];
		out->bind_dst[i] = strings + h->bind_dst_off[i];
		out->bind_ro[i]  = h->bind_ro[i] ? 1 : 0;
	}
	#undef OPTSTR
	out->root_ro = h->root_ro ? 1 : 0;
	out->n_shm = h->n_shm;
	for (uint32_t i = 0; i < h->n_shm; i++) {
		out->shm_name[i] = strings + h->shm_name_off[i];
		out->shm_fd[i]   = (int)h->shm_fd[i];
	}
	out->has_identity = h->has_identity ? 1 : 0;
	if (h->has_identity) out->identity = h->identity;
	out->sigmask = h->sigmask;
	return 0;
}

void tawcroot_exec_state_split(const char *region, uint32_t n,
                               const char **ptrs)
{
	for (uint32_t i = 0; i < n; i++) {
		ptrs[i] = region;
		region += strlen(region) + 1;
	}
	ptrs[n] = (const char *)0;
}
