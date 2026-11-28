/* See include/seqlock.h. */

#include <stddef.h>
#include <stdint.h>

#include "loader_exec.h"
#include "loader_map.h"
#include "raw_sys.h"
#include "seqlock.h"
#include "sysnr.h"

#define MADV_WIPEONFORK_ 18

static uint32_t g_writers_plain;
uint32_t *tawc_seq_writers = &g_writers_plain;

void tawc_seq_init(void)
{
	if (tawc_seq_writers != &g_writers_plain) return;
	size_t len = tawcroot_host_page_size();
	long m = tawc_mmap((void *)0, len,
	                   TAWC_MM_PROT_READ | TAWC_MM_PROT_WRITE,
	                   TAWC_MM_MAP_PRIVATE | TAWC_MM_MAP_ANON, -1, 0);
	if (tawc_loader_mmap_is_err((uintptr_t)m)) return;
	if (TAWC_RAW(TAWC_SYS_madvise, m, (long)len, MADV_WIPEONFORK_,
	             0, 0, 0) != 0) {
		(void)tawc_munmap((void *)(uintptr_t)m, len);
		return;
	}
	uint32_t *w = (uint32_t *)(uintptr_t)m;
	*w = __atomic_load_n(&g_writers_plain, __ATOMIC_RELAXED);
	tawc_seq_writers = w;
}

void tawc_seq_repair(struct tawc_seqlock *l)
{
	uint32_t s = __atomic_load_n(&l->seq, __ATOMIC_SEQ_CST);
	if (!(s & 1) || __atomic_load_n(tawc_seq_writers, __ATOMIC_SEQ_CST))
		return;
	/* Odd, and no writer here: a fork child's copy of a write in
	 * progress. A live writer would have changed `seq` before it
	 * stopped counting, so this CAS fails unless it is inherited.
	 * Claimed at s + 2 (still odd), counted, like a writer. */
	__atomic_fetch_add(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
	if (__atomic_compare_exchange_n(&l->seq, &s, s + 2, 0,
					__ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
		if (__atomic_load_n(&l->staged, __ATOMIC_ACQUIRE) == s)
			for (size_t i = 0; i < l->n; i++)
				__atomic_store_n(&l->data[i],
						 __atomic_load_n(&l->stage[i],
								 __ATOMIC_RELAXED),
						 __ATOMIC_RELAXED);
		__atomic_store_n(&l->seq, s + 3, __ATOMIC_SEQ_CST);
	}
	__atomic_fetch_sub(tawc_seq_writers, 1, __ATOMIC_SEQ_CST);
}
