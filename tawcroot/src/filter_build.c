/* Pure cBPF builder; see filter_build.h. Kept free of raw_sys.h and
 * process globals so the unit tests can run its output through an
 * interpreter.
 *
 * Shape:
 *
 *     LD arch; wrong arch            → KILL_PROCESS
 *     LD nr;   x86_64 nr ≥ 2^30      → ERRNO(ENOSYS)   (x32 ABI)
 *     binary search on nr; untrapped → ALLOW
 *     trapped: predicates (if any) hold, else → ALLOW
 *     tail: ip == stub return        → ALLOW, else TRAP
 *
 * Untrapped numbers reach ALLOW having loaded only arch and nr, which
 * is what lets the kernel's seccomp action cache (5.11+) skip the
 * filter for them; older kernels walk the tree, about 2 log2(n)
 * instructions (19 at most for x86_64's 120 traps; test_filter.c
 * prints the current figures).
 *
 * Inner nodes and matches jump with BPF_JA (32-bit offset), so jt/jf
 * stay tiny constants however large the trap set grows. */

#include <stddef.h>
#include <stdint.h>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

#include "errno_neg.h"
#include "filter_build.h"

#define X32_SYSCALL_BIT 0x40000000u
#define ENOSYS_ERRNO    38
#define LEAF            4               /* linear scan below this */
#define TO_TAIL         0xffffffffu     /* JA placeholder, patched last */

struct bld {
	struct sock_filter *prog;
	size_t cap, n;
	int overflow;
};

static size_t emit(struct bld *b, uint16_t code, uint32_t k, uint8_t jt,
		   uint8_t jf)
{
	if (b->n >= b->cap) {
		b->overflow = 1;
		return b->n;
	}
	b->prog[b->n] = (struct sock_filter){ code, jt, jf, k };
	return b->n++;
}

#define LD(b, off)   emit(b, BPF_LD | BPF_W | BPF_ABS, (off), 0, 0)
#define RET(b, k)    emit(b, BPF_RET | BPF_K, (k), 0, 0)
#define JA(b, k)     emit(b, BPF_JMP | BPF_JA, (k), 0, 0)

/* Low word of args[i] (both arches are little-endian). */
#define ARG_LO(i)    (offsetof(struct seccomp_data, args) + 8 * (i))

/* The JEQ on nr skips every predicate with an 8-bit jf. */
_Static_assert(3 * TAWCROOT_TRAP_PREDS + 1 <= 255, "predicates per nr");

static void emit_match(struct bld *b, const struct tawcroot_trap *t)
{
	if (t->n_preds == 0) {
		emit(b, BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)t->nr, 0, 1);
		JA(b, TO_TAIL);
		return;
	}
	/* Skip LD + Jcc + JA per predicate, then the RET ALLOW. */
	emit(b, BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)t->nr, 0,
	     (uint8_t)(3 * t->n_preds + 1));
	for (int i = 0; i < t->n_preds; i++) {
		const tawcroot_trap_pred *p = &t->preds[i];
		uint16_t op = p->op == TAWC_TRAP_ARG_GE ? BPF_JGE : BPF_JEQ;
		LD(b, ARG_LO(p->arg));
		emit(b, BPF_JMP | op | BPF_K, p->k, 0, 1);
		JA(b, TO_TAIL);
	}
	RET(b, SECCOMP_RET_ALLOW);
}

static void emit_tree(struct bld *b, const struct tawcroot_trap *t, size_t n)
{
	if (n <= LEAF) {
		for (size_t i = 0; i < n; i++) emit_match(b, &t[i]);
		RET(b, SECCOMP_RET_ALLOW);
		return;
	}
	size_t mid = n / 2;
	emit(b, BPF_JMP | BPF_JGE | BPF_K, (uint32_t)t[mid].nr, 0, 1);
	size_t ja = JA(b, 0);
	emit_tree(b, t, mid);
	if (!b->overflow) b->prog[ja].k = (uint32_t)(b->n - ja - 1);
	emit_tree(b, t + mid, n - mid);
}

long tawcroot_build_filter(struct sock_filter *prog, size_t prog_cap,
			   const struct tawcroot_trap *traps, size_t n_traps,
			   uint64_t stub_ret_addr, uint32_t audit_arch)
{
	if (!prog || prog_cap == 0 || (n_traps && !traps)) return TAWC_EINVAL;
	for (size_t i = 0; i < n_traps; i++) {
		if (traps[i].nr < 0 || traps[i].n_preds > TAWCROOT_TRAP_PREDS ||
		    (i && traps[i].nr <= traps[i - 1].nr))
			return TAWC_EINVAL;
		for (int j = 0; j < traps[i].n_preds; j++)
			if (traps[i].preds[j].arg > 5) return TAWC_EINVAL;
	}

	struct bld b = { prog, prog_cap > BPF_MAXINSNS ? BPF_MAXINSNS
						       : prog_cap, 0, 0 };
	LD(&b, offsetof(struct seccomp_data, arch));
	emit(&b, BPF_JMP | BPF_JEQ | BPF_K, audit_arch, 1, 0);
	RET(&b, SECCOMP_RET_KILL_PROCESS);
	LD(&b, offsetof(struct seccomp_data, nr));
	if (audit_arch == AUDIT_ARCH_X86_64) {
		emit(&b, BPF_JMP | BPF_JGE | BPF_K, X32_SYSCALL_BIT, 0, 1);
		RET(&b, SECCOMP_RET_ERRNO | ENOSYS_ERRNO);
	}
	emit_tree(&b, traps, n_traps);

	size_t tail = b.n;
	const size_t ip = offsetof(struct seccomp_data, instruction_pointer);
	LD(&b, ip);
	emit(&b, BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)stub_ret_addr, 0, 3);
	LD(&b, ip + 4);
	emit(&b, BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(stub_ret_addr >> 32),
	     0, 1);
	RET(&b, SECCOMP_RET_ALLOW);
	RET(&b, SECCOMP_RET_TRAP);
	if (b.overflow) return TAWC_E2BIG;

	for (size_t i = 0; i < tail; i++)
		if (prog[i].code == (BPF_JMP | BPF_JA) && prog[i].k == TO_TAIL)
			prog[i].k = (uint32_t)(tail - i - 1);
	return (long)b.n;
}
