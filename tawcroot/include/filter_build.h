/* Pure cBPF-program builder for the tawcroot seccomp filter, apart from
 * filter.c so the unit tests can build and interpret the program
 * without installing it. */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <linux/filter.h>

/* A trap that only applies to some argument values: it holds when the
 * low 32 bits of args[arg] are >= k (GE) or == k (EQ). */
enum { TAWC_TRAP_ARG_GE = 1, TAWC_TRAP_ARG_EQ };
typedef struct {
	uint8_t  op;
	uint8_t  arg;
	uint32_t k;
} tawcroot_trap_pred;

#define TAWCROOT_TRAP_PREDS 12

/* One trapped syscall: TRAP when any predicate holds, or always when
 * there are none. */
struct tawcroot_trap {
	int                nr;
	int                n_preds;
	tawcroot_trap_pred preds[TAWCROOT_TRAP_PREDS];
};

/* Build the program into `prog` (capacity `prog_cap`). `traps` must be
 * sorted by nr, without duplicates. A trapped syscall issued from
 * `stub_ret_addr` (the address right after the stub's syscall
 * instruction, which the kernel reports as instruction_pointer) is
 * allowed; any other arch than `audit_arch` is KILL_PROCESS. Returns
 * the program length, -E2BIG when it does not fit (or exceeds
 * BPF_MAXINSNS), -EINVAL on bad input. */
long tawcroot_build_filter(struct sock_filter *prog, size_t prog_cap,
			   const struct tawcroot_trap *traps, size_t n_traps,
			   uint64_t stub_ret_addr, uint32_t audit_arch);
