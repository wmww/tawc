/* Initial-stack synthesizer. See include/loader_stack.h.
 *
 * Pure data construction — no syscalls. Compile into both
 * production and PROD_C_FOR_TESTS so the unit tests exercise the
 * same code that runs in the guest exec path. */

#include <stddef.h>
#include <stdint.h>

#include "errno_neg.h"
#include "loader_stack.h"
#include "tawc_string.h"
#include "stack_budget.h"

/* Bootstrap-only: runs on tawcroot's own full-size stack, never on a
 * guest thread's stack. */
TAWCROOT_FRAME_CAP_EXEMPT

/* Entries we emit ourselves, AT_NULL included. */
#define OWN_AUXV 15
/* Bound on forwarded host entries (the kernel emits about 25). */
#define MAX_AUXV 96

/* Round a uintptr_t down to a power-of-two boundary. */
static inline uintptr_t align_down(uintptr_t v, uintptr_t a)
{ return v & ~(a - 1); }

static int host_auxv_forwarded(uint64_t t)
{
	switch (t) {
	case TAWC_AT_NULL: case TAWC_AT_IGNORE: case TAWC_AT_EXECFD:
	case TAWC_AT_PHDR: case TAWC_AT_PHENT: case TAWC_AT_PHNUM:
	case TAWC_AT_BASE: case TAWC_AT_ENTRY:
	case TAWC_AT_UID: case TAWC_AT_EUID: case TAWC_AT_GID: case TAWC_AT_EGID:
	case TAWC_AT_PLATFORM: case TAWC_AT_SECURE: case TAWC_AT_BASE_PLATFORM:
	case TAWC_AT_RANDOM: case TAWC_AT_EXECFN:
		return 0;
	}
	return 1;
}

size_t tawc_loader_stack_bytes(const struct tawc_loader_stack_input *in)
{
	size_t n = 16 + strlen(in->at_platform) + 1 + strlen(in->at_execfn) + 1;
	size_t ptrs = 1 /* argc */ + 2 /* NULLs */;
	for (int i = 0; i < in->argc; i++, ptrs++)
		n += strlen(in->argv[i]) + 1;
	for (int i = 0; in->envp[i]; i++, ptrs++)
		n += strlen(in->envp[i]) + 1;
	return n + ptrs * sizeof(uintptr_t) +
	       (OWN_AUXV + MAX_AUXV) * sizeof(struct tawc_loader_aux_entry) + 16;
}

long tawc_loader_build_stack(void *region_low, size_t region_size,
                             const struct tawc_loader_stack_input *in,
                             struct tawc_loader_stack_out *out)
{
	if (!region_low || !in || !out) return TAWC_EINVAL;
	if (in->argc < 0 || !in->argv || !in->envp) return TAWC_EINVAL;
	if (!in->at_random16 || !in->at_execfn || !in->at_platform)
		return TAWC_EINVAL;
	for (int i = 0; i < in->argc; i++)
		if (!in->argv[i]) return TAWC_EINVAL;

	int envc = 0;
	while (in->envp[envc]) envc++;

	uintptr_t lo = (uintptr_t)region_low;
	uintptr_t hi = lo + region_size;

	/* ---- Step 1: lay out strings at the high end. ----
	 *
	 * Walk down from `hi`, writing strings; record each pointer so we
	 * can store it in the matching argv[]/envp[]/auxv slot below.
	 * Strings are written in reverse logical order so that argv[0]
	 * is at the lowest address among argv strings, matching kernel
	 * convention (not actually required by glibc, but keeps the
	 * memory layout intuitive when debugging /proc/<pid>/maps). */

	uintptr_t cur = hi;

	uintptr_t addr_random;
	{
		size_t n = 16;
		if (cur - lo < n) return TAWC_ENOMEM;
		cur -= n;
		memcpy((void *)cur, in->at_random16, n);
		addr_random = cur;
	}

	uintptr_t addr_platform;
	{
		size_t n = strlen(in->at_platform) + 1;
		if (cur - lo < n) return TAWC_ENOMEM;
		cur -= n;
		memcpy((void *)cur, in->at_platform, n);
		addr_platform = cur;
	}

	uintptr_t addr_execfn;
	{
		size_t n = strlen(in->at_execfn) + 1;
		if (cur - lo < n) return TAWC_ENOMEM;
		cur -= n;
		memcpy((void *)cur, in->at_execfn, n);
		addr_execfn = cur;
	}

	/* envp/argv strings: written in reverse logical order, so argv
	 * strings then envp strings sit back to back from the lowest
	 * address up; step 4 rebuilds the pointers by walking them (no
	 * per-string pointer array, so no cap on argc/envc). */
	for (int i = envc - 1; i >= 0; i--) {
		size_t n = strlen(in->envp[i]) + 1;
		if (cur - lo < n) return TAWC_ENOMEM;
		cur -= n;
		memcpy((void *)cur, in->envp[i], n);
	}
	for (int i = in->argc - 1; i >= 0; i--) {
		size_t n = strlen(in->argv[i]) + 1;
		if (cur - lo < n) return TAWC_ENOMEM;
		cur -= n;
		memcpy((void *)cur, in->argv[i], n);
	}

	uintptr_t strings_lo = cur;

	/* ---- Step 2: build the auxv entries in a temporary array. ----
	 * Ours first, then the host's (order doesn't matter to consumers;
	 * AT_NULL must be last). */
	struct tawc_loader_aux_entry aux[OWN_AUXV + MAX_AUXV];
	unsigned na = 0;

	#define AUX(t, v) do { \
		aux[na].a_type = (t); aux[na].a_val = (v); na++; \
	} while (0)

	AUX(TAWC_AT_PHDR,    (uint64_t)in->at_phdr);
	AUX(TAWC_AT_PHENT,   (uint64_t)in->at_phent);
	AUX(TAWC_AT_PHNUM,   (uint64_t)in->at_phnum);
	AUX(TAWC_AT_BASE,    (uint64_t)in->at_base);
	AUX(TAWC_AT_ENTRY,   (uint64_t)in->at_entry);
	AUX(TAWC_AT_UID,     in->at_uid);
	AUX(TAWC_AT_EUID,    in->at_euid);
	AUX(TAWC_AT_GID,     in->at_gid);
	AUX(TAWC_AT_EGID,    in->at_egid);
	AUX(TAWC_AT_SECURE,  0);
	AUX(TAWC_AT_RANDOM,  (uint64_t)addr_random);
	AUX(TAWC_AT_PLATFORM,(uint64_t)addr_platform);
	AUX(TAWC_AT_EXECFN,  (uint64_t)addr_execfn);
	for (const struct tawc_loader_aux_entry *h = in->host_auxv;
	     h && h->a_type != TAWC_AT_NULL; h++) {
		if (!host_auxv_forwarded(h->a_type)) continue;
		if (na >= OWN_AUXV - 1 + MAX_AUXV) return TAWC_ENOMEM;
		AUX(h->a_type, h->a_val);
	}
	AUX(TAWC_AT_NULL,    0);
	#undef AUX

	/* ---- Step 3: compute SP so that argc lands 16-byte aligned. ----
	 * Below the strings_lo cursor we'll write (high → low):
	 *   auxv (na * 16 bytes)
	 *   envp ptrs ((envc + 1) * 8)
	 *   argv ptrs ((argc + 1) * 8)
	 *   argc (8)
	 * SP = bottom of argc. Pad above auxv with zero bytes if needed
	 * so SP is 16-aligned. */
	size_t aux_bytes = (size_t)na * 16;
	size_t envp_bytes = (size_t)(envc + 1) * sizeof(uintptr_t);
	size_t argv_bytes = (size_t)(in->argc + 1) * sizeof(uintptr_t);
	size_t vec_bytes = sizeof(uintptr_t) /* argc */
	                 + argv_bytes + envp_bytes + aux_bytes;

	uintptr_t sp = align_down(strings_lo - vec_bytes, 16);
	if (sp < lo) return TAWC_ENOMEM;

	/* ---- Step 4: write the vectors at SP. ---- */
	uintptr_t w = sp;

	/* argc */
	*(uint64_t *)w = (uint64_t)in->argc;
	w += sizeof(uint64_t);

	/* argv ptrs + NULL, then envp ptrs + NULL, walking the strings */
	uintptr_t str = strings_lo;
	for (int i = 0; i < in->argc; i++) {
		*(uint64_t *)w = (uint64_t)str;
		w += sizeof(uint64_t);
		str += strlen((const char *)str) + 1;
	}
	*(uint64_t *)w = 0;
	w += sizeof(uint64_t);

	for (int i = 0; i < envc; i++) {
		*(uint64_t *)w = (uint64_t)str;
		w += sizeof(uint64_t);
		str += strlen((const char *)str) + 1;
	}
	*(uint64_t *)w = 0;
	w += sizeof(uint64_t);

	/* auxv (already includes AT_NULL terminator) */
	for (unsigned i = 0; i < na; i++) {
		*(uint64_t *)w = aux[i].a_type;
		w += sizeof(uint64_t);
		*(uint64_t *)w = aux[i].a_val;
		w += sizeof(uint64_t);
	}

	out->sp      = sp;
	out->data_lo = sp;
	out->data_hi = hi;
	return 0;
}

void tawc_loader_walk_stack(uintptr_t sp,
                            int *out_argc,
                            char *const **out_argv,
                            char *const **out_envp,
                            const struct tawc_loader_aux_entry **out_auxv)
{
	uintptr_t w = sp;
	int argc = (int)*(uint64_t *)w;
	w += sizeof(uint64_t);

	char *const *argv = (char *const *)w;
	w += (size_t)(argc + 1) * sizeof(uintptr_t);

	char *const *envp = (char *const *)w;
	while (*(uint64_t *)w) w += sizeof(uint64_t);
	w += sizeof(uint64_t);  /* skip NULL */

	const struct tawc_loader_aux_entry *auxv =
	    (const struct tawc_loader_aux_entry *)w;

	if (out_argc)  *out_argc  = argc;
	if (out_argv)  *out_argv  = argv;
	if (out_envp)  *out_envp  = envp;
	if (out_auxv)  *out_auxv  = auxv;
}
