/* Seqlock over u32 words, for small process-wide state the SIGSYS
 * handler reads (identity.c, signal_shadow.c).
 *
 * Even sequence = stable, odd = writer in progress. Writers serialize
 * on the sequence word with a CAS; readers retry a copy that raced a
 * writer. Every data word is a relaxed atomic, so a torn copy is
 * discarded rather than being a data race. Lock-free inline atomics
 * only: async-signal-safe, no libgcc outline calls. Writers run inside
 * the SIGSYS handler with all signals masked (or single-threaded at
 * init), so a writer can't be interrupted by one of its own thread's
 * readers.
 *
 * Fork during a write. A fork while another thread holds the writer
 * side gives the child an odd sequence that nothing will ever end. So
 * writers also count themselves in tawc_seq_writers, a word in a
 * MADV_WIPEONFORK page: a fork child reads 0 there, while CLONE_VM
 * children and threads share the live count. A sequence that stays odd
 * with no writer counted was inherited, and the next reader or writer
 * repairs it: it claims the lock and finishes the write from `stage`, a
 * complete copy of the new data the writer makes (and marks with
 * `staged`) before touching `data`, or else leaves the old data. Where
 * the page can't be set up (pre-4.14 kernels) the count is a plain
 * word and a child of such a fork still spins. */

#pragma once

#include <stddef.h>
#include <stdint.h>

_Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0),
	       "uint32_t atomics must be lock-free for AS-safety");

struct tawc_seqlock {
	uint32_t  seq;
	uint32_t  staged;  /* odd seq whose new data `stage` holds */
	uint32_t *data;
	uint32_t *stage;
	size_t    n;       /* words in data and stage */
};

/* Writers active in this address space. */
extern uint32_t *tawc_seq_writers;

/* Point tawc_seq_writers at a wipe-on-fork page. Once per process
 * image, single-threaded; later calls are no-ops. */
void tawc_seq_init(void);

/* A sequence `l` has held odd for a while: repair it if no writer in
 * this address space holds it. */
void tawc_seq_repair(struct tawc_seqlock *l);

#define TAWC_SEQ_REPAIR_SPINS 1024

static inline void tawc_seq_read(struct tawc_seqlock *l, uint32_t *dst)
{
	for (unsigned spins = 0;;) {
		uint32_t s = __atomic_load_n(&l->seq, __ATOMIC_ACQUIRE);
		if (s & 1) {
			if (++spins % TAWC_SEQ_REPAIR_SPINS == 0)
				tawc_seq_repair(l);
			continue;
		}
		for (size_t i = 0; i < l->n; i++)
			dst[i] = __atomic_load_n(&l->data[i], __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&l->seq, __ATOMIC_RELAXED) == s) return;
	}
}

/* Claim the writer side; returns the (even) sequence to pass to
 * tawc_seq_write_end. While held the data is stable, so the writer may
 * read it with plain loads to compute its update. */
static inline uint32_t tawc_seq_write_begin(struct tawc_seqlock *l)
{
	for (unsigned spins = 0;;) {
		uint32_t s = __atomic_load_n(&l->seq, __ATOMIC_RELAXED);
		if (s & 1) {
			if (++spins % TAWC_SEQ_REPAIR_SPINS == 0)
				tawc_seq_repair(l);
			continue;
		}
		/* Counted before the sequence goes odd, uncounted after it
		 * is even again: odd and uncounted means inherited. */
		__atomic_fetch_add(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
		if (__atomic_compare_exchange_n(&l->seq, &s, s + 1, 0,
						__ATOMIC_SEQ_CST,
						__ATOMIC_RELAXED)) {
			/* The odd store must be visible before any data
			 * store (write_seqcount_begin's smp_wmb). */
			__atomic_thread_fence(__ATOMIC_RELEASE);
			return s;
		}
		__atomic_fetch_sub(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
	}
}

/* Publish `l->n` words from `src` and release. Passing the unchanged
 * data is fine: it only costs concurrent readers a retry. */
static inline void tawc_seq_write_end(struct tawc_seqlock *l, uint32_t s,
				      const uint32_t *src)
{
	for (size_t i = 0; i < l->n; i++)
		__atomic_store_n(&l->stage[i], src[i], __ATOMIC_RELAXED);
	__atomic_store_n(&l->staged, s + 1, __ATOMIC_RELEASE);
	for (size_t i = 0; i < l->n; i++)
		__atomic_store_n(&l->data[i], src[i], __ATOMIC_RELAXED);
	__atomic_store_n(&l->seq, s + 2, __ATOMIC_SEQ_CST);
	__atomic_fetch_sub(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
}
