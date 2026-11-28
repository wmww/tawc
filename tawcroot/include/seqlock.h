/* Seqlock over u32 words, for small process-wide state the SIGSYS
 * handler reads (identity.c, signal_shadow.c).
 *
 * Even sequence = stable, odd = writer in progress. Writers serialize
 * on the sequence word with a CAS; readers retry a copy that raced a
 * writer. Every data word is a relaxed atomic, so a torn copy is
 * discarded rather than being a data race. Lock-free inline atomics
 * only: async-signal-safe, no libgcc outline calls.
 *
 * Known bounded failure: a fork while another thread holds the writer
 * side leaves the child's sequence odd forever (readers spin). Writers
 * run inside the SIGSYS handler with all signals masked, so a writer
 * can't be interrupted by one of its own thread's readers. */

#pragma once

#include <stddef.h>
#include <stdint.h>

_Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0),
	       "uint32_t atomics must be lock-free for AS-safety");

static inline void tawc_seq_read(const uint32_t *seq, uint32_t *dst,
				 const uint32_t *src, size_t n)
{
	for (;;) {
		uint32_t s = __atomic_load_n(seq, __ATOMIC_ACQUIRE);
		if (s & 1) continue;
		for (size_t i = 0; i < n; i++)
			dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(seq, __ATOMIC_RELAXED) == s) return;
	}
}

/* Claim the writer side; returns the (even) sequence to pass to
 * tawc_seq_write_end. While held the data is stable, so the writer may
 * read it with plain loads to compute its update. */
static inline uint32_t tawc_seq_write_begin(uint32_t *seq)
{
	for (;;) {
		uint32_t s = __atomic_load_n(seq, __ATOMIC_RELAXED);
		if (s & 1) continue;
		if (__atomic_compare_exchange_n(seq, &s, s + 1, 0,
						__ATOMIC_ACQUIRE,
						__ATOMIC_RELAXED)) {
			/* The odd store must be visible before any data
			 * store (write_seqcount_begin's smp_wmb). */
			__atomic_thread_fence(__ATOMIC_RELEASE);
			return s;
		}
	}
}

/* Publish `n` words and release. Passing the unchanged data is fine:
 * it only costs concurrent readers a retry. */
static inline void tawc_seq_write_end(uint32_t *seq, uint32_t s,
				      uint32_t *dst, const uint32_t *src,
				      size_t n)
{
	for (size_t i = 0; i < n; i++)
		__atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
	__atomic_store_n(seq, s + 2, __ATOMIC_RELEASE);
}
