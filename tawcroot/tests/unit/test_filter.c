/* Unit tests for the cBPF builder (filter_build.c): run the generated
 * program through a small interpreter and compare it with a direct
 * statement of the policy, over the real registration list. */

#include <cleat/test.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

#include "dispatch.h"
#include "filter_build.h"
#include "ioctl_cmds.h"
#include "sysnr.h"

#define BPF_BAD 0xfffffffeu
#define ENOSYS_RET (SECCOMP_RET_ERRNO | 38)

/* Interpreter for the subset the builder emits. *steps counts executed
 * instructions; *loads_other is set when anything but nr/arch is
 * loaded on the path (the kernel's action cache then gives up). */
static uint32_t run(const struct sock_filter *prog, size_t len,
		    const struct seccomp_data *d, int *steps, int *loads_other)
{
	uint32_t A = 0;
	size_t pc = 0;
	int st = 0, other = 0;
	while (pc < len) {
		const struct sock_filter in = prog[pc++];
		st++;
		switch (in.code) {
		case BPF_LD | BPF_W | BPF_ABS:
			if (in.k + 4 > sizeof *d || in.k % 4) return BPF_BAD;
			memcpy(&A, (const char *)d + in.k, 4);
			if (in.k != offsetof(struct seccomp_data, nr) &&
			    in.k != offsetof(struct seccomp_data, arch))
				other = 1;
			break;
		case BPF_JMP | BPF_JA:
			pc += in.k;
			break;
		case BPF_JMP | BPF_JEQ | BPF_K:
			pc += A == in.k ? in.jt : in.jf;
			break;
		case BPF_JMP | BPF_JGE | BPF_K:
			pc += A >= in.k ? in.jt : in.jf;
			break;
		case BPF_RET | BPF_K:
			if (steps) *steps = st;
			if (loads_other) *loads_other = other;
			return in.k;
		default:
			return BPF_BAD;
		}
	}
	return BPF_BAD;
}

/* The policy, stated directly. */
static uint32_t reference(const struct tawcroot_trap *t, size_t n,
			  uint64_t stub, uint32_t arch,
			  const struct seccomp_data *d)
{
	if (d->arch != arch) return SECCOMP_RET_KILL_PROCESS;
	if (arch == AUDIT_ARCH_X86_64 && (uint32_t)d->nr >= 0x40000000u)
		return ENOSYS_RET;
	for (size_t i = 0; i < n; i++) {
		if (t[i].nr != d->nr) continue;
		int hit = t[i].n_preds == 0;
		for (int j = 0; j < t[i].n_preds; j++) {
			const tawcroot_trap_pred *p = &t[i].preds[j];
			uint32_t v = (uint32_t)d->args[p->arg];
			if (p->op == TAWC_TRAP_ARG_GE ? v >= p->k : v == p->k)
				hit = 1;
		}
		if (!hit) return SECCOMP_RET_ALLOW;
		return d->instruction_pointer == stub ? SECCOMP_RET_ALLOW
						      : SECCOMP_RET_TRAP;
	}
	return SECCOMP_RET_ALLOW;
}

#define STUB 0x40006789abcdef00ULL

static struct sock_filter g_prog[BPF_MAXINSNS];

static long build(const struct tawcroot_trap *t, size_t n, uint32_t arch)
{
	return tawcroot_build_filter(g_prog, BPF_MAXINSNS, t, n, STUB, arch);
}

/* The production trap set, as filter.c assembles it. */
static size_t real_traps(struct tawcroot_trap *out, size_t cap)
{
	tawcroot_dispatch_init();
	int nrs[TAWCROOT_DISPATCH_MAX];
	size_t n = tawcroot_dispatch_trap_list(nrs, TAWCROOT_DISPATCH_MAX);
	for (size_t i = 0; i < n && i < cap; i++)
		tawcroot_dispatch_trap(nrs[i], &out[i]);
	return n;
}

static const uint64_t IPS[] = {
	STUB, STUB + 2, STUB - 4, (STUB & 0xffffffffu) | (1ULL << 40),
	STUB & 0xffffffff00000000ULL,
};
static const uint64_t ARGS[] = { 0, 7, 17, 999, 1000, 1001, 0xffffffffu,
				 0x100000000ULL | 1000 };

/* Every registered nr and its neighbours, each IP, each argument shape,
 * both arches' prologues: program == reference. */
test(filter_matches_policy_for_registered_set)
{
	static struct tawcroot_trap t[TAWCROOT_DISPATCH_MAX];
	size_t n = real_traps(t, TAWCROOT_DISPATCH_MAX);
	test_true(n > 50);

	const uint32_t arches[] = { AUDIT_ARCH_X86_64, AUDIT_ARCH_AARCH64 };
	long mismatches = 0, checked = 0;
	for (size_t a = 0; a < 2; a++) {
		long len = build(t, n, arches[a]);
		test_true(len > 0);
		for (size_t i = 0; i < n; i++) {
			for (int dn = -1; dn <= 1; dn++) {
				struct seccomp_data d = {
					.nr = t[i].nr + dn, .arch = arches[a],
				};
				for (size_t ip = 0; ip < sizeof IPS / 8; ip++)
				for (size_t g = 0; g < sizeof ARGS / 8; g++)
				for (int k = 0; k < 6; k++) {
					d.instruction_pointer = IPS[ip];
					memset(d.args, 0, sizeof d.args);
					d.args[k] = ARGS[g];
					uint32_t want = reference(t, n, STUB,
								  arches[a], &d);
					uint32_t got = run(g_prog, (size_t)len,
							   &d, 0, 0);
					mismatches += want != got;
					checked++;
				}
			}
		}
	}
	test_int_eq(mismatches, 0);
	test_true(checked > 10000);
}

/* What the kernel's action cache needs: every untrapped nr reaches
 * ALLOW having loaded only arch and nr; a trapped one never does.
 * Also bounds the walk for kernels without the cache. */
test(filter_untrapped_numbers_are_constant_allow)
{
	static struct tawcroot_trap t[TAWCROOT_DISPATCH_MAX];
	size_t n = real_traps(t, TAWCROOT_DISPATCH_MAX);
	long len = build(t, n, AUDIT_ARCH_X86_64);
	test_true(len > 0);

	int max_untrapped = 0, max_trapped = 0;
	for (int nr = 0; nr < TAWCROOT_DISPATCH_MAX; nr++) {
		struct seccomp_data d = { .nr = nr, .arch = AUDIT_ARCH_X86_64,
					  .instruction_pointer = STUB + 2 };
		int steps = 0, other = 0;
		uint32_t r = run(g_prog, (size_t)len, &d, &steps, &other);
		int trapped = tawcroot_dispatch_get(nr) != NULL;
		if (!trapped) {
			test_int_eq(r, SECCOMP_RET_ALLOW);
			test_int_eq(other, 0);
			if (steps > max_untrapped) max_untrapped = steps;
		} else {
			test_int_eq(other, 1);
			if (steps > max_trapped) max_trapped = steps;
		}
	}
	printf("    %zu traps, %ld insns; worst path untrapped %d, trapped %d\n",
	       n, len, max_untrapped, max_trapped);
	test_true(max_untrapped <= 24);
	test_true(max_trapped <= 64);
}

/* Spot-check the registered predicates themselves. */
test(filter_registered_predicates)
{
	static struct tawcroot_trap t[TAWCROOT_DISPATCH_MAX];
	size_t n = real_traps(t, TAWCROOT_DISPATCH_MAX);
	long len = build(t, n, AUDIT_ARCH_X86_64);
	struct seccomp_data d = { .arch = AUDIT_ARCH_X86_64,
				  .instruction_pointer = STUB + 2 };
	d.nr = TAWC_SYS_close;
	d.args[0] = 999;
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), SECCOMP_RET_ALLOW);
	d.args[0] = 1000;
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), SECCOMP_RET_TRAP);
	d.nr = TAWC_SYS_getsockopt;
	d.args[1] = 1;   /* SOL_SOCKET */
	d.args[2] = 4;   /* SO_ERROR */
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), SECCOMP_RET_ALLOW);
	d.args[2] = 17;  /* SO_PEERCRED */
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), SECCOMP_RET_TRAP);
}

test(filter_x32_numbers_are_enosys)
{
	struct tawcroot_trap t[] = { { .nr = TAWC_SYS_openat } };
	struct seccomp_data d = {
		.nr = 0x40000000 | TAWC_SYS_openat, .arch = AUDIT_ARCH_X86_64,
		.instruction_pointer = STUB + 2,
	};
	long len = build(t, 1, AUDIT_ARCH_X86_64);
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), ENOSYS_RET);
	d.nr = -1;
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), ENOSYS_RET);
	/* arm64 has no such ABI: nothing to catch. */
	len = build(t, 1, AUDIT_ARCH_AARCH64);
	d.arch = AUDIT_ARCH_AARCH64;
	d.nr = 0x40000000 | TAWC_SYS_openat;
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), SECCOMP_RET_ALLOW);
}

test(filter_predicates)
{
	struct tawcroot_trap t[] = {
		{ .nr = 3, .n_preds = 1,
		  .preds = { { TAWC_TRAP_ARG_GE, 0, 1000 } } },
		{ .nr = 55, .n_preds = 2,
		  .preds = { { TAWC_TRAP_ARG_EQ, 2, 17 },
			     { TAWC_TRAP_ARG_EQ, 1, 4 } } },
	};
	long len = build(t, 2, AUDIT_ARCH_X86_64);
	struct seccomp_data d = { .nr = 3, .arch = AUDIT_ARCH_X86_64,
				  .instruction_pointer = STUB + 2 };
	const struct { int nr; int arg; uint64_t v; uint32_t want; } T[] = {
		{ 3, 0, 999, SECCOMP_RET_ALLOW },
		{ 3, 0, 1000, SECCOMP_RET_TRAP },
		{ 3, 0, 0xffffffffu, SECCOMP_RET_TRAP },
		/* Only the low word counts, as for the kernel's int fd. */
		{ 3, 0, 0x100000000ULL | 5, SECCOMP_RET_ALLOW },
		{ 55, 2, 17, SECCOMP_RET_TRAP },
		{ 55, 1, 4, SECCOMP_RET_TRAP },
		{ 55, 2, 4, SECCOMP_RET_ALLOW },
		{ 55, 0, 17, SECCOMP_RET_ALLOW },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		d.nr = T[i].nr;
		memset(d.args, 0, sizeof d.args);
		d.args[T[i].arg] = T[i].v;
		test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), T[i].want);
	}
	/* From the stub every trap is allowed. */
	d.instruction_pointer = STUB;
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), SECCOMP_RET_ALLOW);
}

test(filter_wrong_arch_is_kill)
{
	struct tawcroot_trap t[] = { { .nr = 1 } };
	long len = build(t, 1, AUDIT_ARCH_X86_64);
	struct seccomp_data d = { .nr = 99, .arch = AUDIT_ARCH_I386 };
	test_int_eq(run(g_prog, (size_t)len, &d, 0, 0),
		    SECCOMP_RET_KILL_PROCESS);
}

/* Far more traps than any jt/jf could span: BPF_JA carries the long
 * jumps, and every listed nr still traps. */
test(filter_large_trap_set)
{
	static struct tawcroot_trap t[1000];
	for (int i = 0; i < 1000; i++)
		t[i] = (struct tawcroot_trap){ .nr = 3 * i };
	long len = build(t, 1000, AUDIT_ARCH_AARCH64);
	test_true(len > 0 && len < BPF_MAXINSNS);
	for (int nr = 0; nr < 3000; nr++) {
		struct seccomp_data d = { .nr = nr, .arch = AUDIT_ARCH_AARCH64,
					  .instruction_pointer = STUB + 4 };
		uint32_t want = nr % 3 ? SECCOMP_RET_ALLOW : SECCOMP_RET_TRAP;
		test_int_eq(run(g_prog, (size_t)len, &d, 0, 0), want);
	}
}

test(filter_builder_rejects_bad_input)
{
	struct tawcroot_trap unsorted[] = { { .nr = 5 }, { .nr = 5 } };
	test_int_eq(build(unsorted, 2, AUDIT_ARCH_X86_64), -22);
	struct tawcroot_trap bad_arg[] = {
		{ .nr = 1, .n_preds = 1, .preds = { { TAWC_TRAP_ARG_EQ, 6, 0 } } },
	};
	test_int_eq(build(bad_arg, 1, AUDIT_ARCH_X86_64), -22);
	struct tawcroot_trap one[] = { { .nr = 1 } };
	struct sock_filter tiny[4];
	test_int_eq(tawcroot_build_filter(tiny, 4, one, 1, STUB,
					  AUDIT_ARCH_X86_64), -7);
	static struct tawcroot_trap many[3000];
	for (int i = 0; i < 3000; i++) many[i] = (struct tawcroot_trap){ .nr = i };
	test_int_eq(build(many, 3000, AUDIT_ARCH_X86_64), -7);
}

/* ioctl traps exactly for the handler's commands (low word only, like
 * the kernel's unsigned int cmd), and narrowing it changed nothing
 * for any other syscall: same verdicts as with ioctl unconditional. */
test(filter_ioctl_traps_only_handled_cmds)
{
	static struct tawcroot_trap t[TAWCROOT_DISPATCH_MAX];
	static struct tawcroot_trap old[TAWCROOT_DISPATCH_MAX];
	static struct sock_filter old_prog[BPF_MAXINSNS];
	size_t n = real_traps(t, TAWCROOT_DISPATCH_MAX);
	memcpy(old, t, sizeof t);
	for (size_t i = 0; i < n; i++)
		if (old[i].nr == TAWC_SYS_ioctl) old[i].n_preds = 0;
	static const uint32_t cmds[] = { TAWC_IOCTL_TRAPPED_CMDS };
	size_t nc = sizeof cmds / sizeof cmds[0];

	const uint32_t arches[] = { AUDIT_ARCH_X86_64, AUDIT_ARCH_AARCH64 };
	for (size_t a = 0; a < 2; a++) {
		long len = build(t, n, arches[a]);
		long olen = tawcroot_build_filter(old_prog, BPF_MAXINSNS, old,
						  n, STUB, arches[a]);
		test_true(len > 0 && olen > 0);
		struct seccomp_data d = { .arch = arches[a],
					  .instruction_pointer = STUB + 2 };

		/* The cmd table, with junk in the high word. */
		d.nr = TAWC_SYS_ioctl;
		long hits = 0;
		for (uint64_t hi = 0; hi < 2; hi++)
		for (uint32_t c = 0x5400; c < 0x8a00; c++) {
			d.args[1] = hi << 32 | c;
			int listed = 0;
			for (size_t k = 0; k < nc; k++) listed |= cmds[k] == c;
			uint32_t r = run(g_prog, (size_t)len, &d, 0, 0);
			uint32_t want = listed ? SECCOMP_RET_TRAP
					       : SECCOMP_RET_ALLOW;
			test_int_eq(r, want);
			hits += listed;
		}
		for (size_t k = 0; k < nc; k++) {
			d.args[1] = cmds[k];
			test_int_eq(run(g_prog, (size_t)len, &d, 0, 0),
				    SECCOMP_RET_TRAP);
			int next_listed = 0;
			for (size_t j = 0; j < nc; j++)
				next_listed |= cmds[j] == cmds[k] + 1;
			if (next_listed) continue;
			d.args[1] = (uint64_t)cmds[k] + 1;
			test_int_eq(run(g_prog, (size_t)len, &d, 0, 0),
				    SECCOMP_RET_ALLOW);
		}
		/* Every listed cmd below 0x8a00 was seen, high word 0 and 1. */
		test_int_eq(hits, 2 * 7);
		d.instruction_pointer = STUB;
		d.args[1] = cmds[0];
		test_int_eq(run(g_prog, (size_t)len, &d, 0, 0),
			    SECCOMP_RET_ALLOW);

		long diff = 0;
		for (int nr = -2; nr < TAWCROOT_DISPATCH_MAX; nr++) {
			if (nr == TAWC_SYS_ioctl) continue;
			for (size_t ip = 0; ip < sizeof IPS / 8; ip++)
			for (size_t g = 0; g < sizeof ARGS / 8; g++)
			for (int k = 0; k < 6; k++) {
				struct seccomp_data e = {
					.nr = nr, .arch = arches[a],
					.instruction_pointer = IPS[ip],
				};
				e.args[k] = ARGS[g];
				diff += run(g_prog, (size_t)len, &e, 0, 0) !=
					run(old_prog, (size_t)olen, &e, 0, 0);
			}
		}
		test_int_eq(diff, 0);
	}
}
