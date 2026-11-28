/* See include/signal_shadow.h. Lock-free atomics only, no syscalls. */

#include <stddef.h>
#include <stdint.h>

#include "seqlock.h"
#include "signal_shadow.h"
#include "tawc_string.h"

_Static_assert(__atomic_always_lock_free(sizeof(int), 0),
	       "int atomics must be lock-free for AS-safety");

/* Tids whose guest mask holds SIGSYS; 0 = free. Each thread only ever
 * writes its own entry, so claiming a free slot is the only race. */
static int g_blocked[TAWC_SIGSHADOW_TIDS];

static int blocked_find(int tid)
{
	for (int k = 0; k < TAWC_SIGSHADOW_TIDS; k++)
		if (__atomic_load_n(&g_blocked[k], __ATOMIC_RELAXED) == tid)
			return k;
	return -1;
}

int tawc_sigshadow_blocked_get(int tid)
{
	return tid > 0 && blocked_find(tid) >= 0;
}

void tawc_sigshadow_blocked_set(int tid, int blocked)
{
	if (tid <= 0) return;
	if (!blocked) {
		int k = blocked_find(tid);
		if (k >= 0) __atomic_store_n(&g_blocked[k], 0, __ATOMIC_RELAXED);
		return;
	}
	/* One pass: already there, else the first free slot onward. */
	int k, first_free = TAWC_SIGSHADOW_TIDS;
	for (k = 0; k < TAWC_SIGSHADOW_TIDS; k++) {
		int v = __atomic_load_n(&g_blocked[k], __ATOMIC_RELAXED);
		if (v == tid) return;
		if (!v && first_free == TAWC_SIGSHADOW_TIDS) first_free = k;
	}
	for (k = first_free; k < TAWC_SIGSHADOW_TIDS; k++) {
		int free_tid = 0;
		if (__atomic_compare_exchange_n(&g_blocked[k], &free_tid, tid,
						0, __ATOMIC_RELAXED,
						__ATOMIC_RELAXED))
			return;
	}
	/* Full: drop the bit. Readback then omits SIGSYS, nothing worse. */
}

#define ACTION_WORDS (TAWC_KERN_SIGACTION_SIZE / sizeof(uint32_t))

static uint32_t g_action[ACTION_WORDS], g_action_stage[ACTION_WORDS];
static struct tawc_seqlock g_action_lock = {
	.data = g_action, .stage = g_action_stage, .n = ACTION_WORDS,
};

void tawc_sigshadow_action_get(void *out)
{
	uint32_t w[ACTION_WORDS];
	tawc_seq_read(&g_action_lock, w);
	memcpy(out, w, sizeof w);
}

void tawc_sigshadow_action_set(const void *in)
{
	uint32_t w[ACTION_WORDS];
	memcpy(w, in, sizeof w);
	uint32_t s = tawc_seq_write_begin(&g_action_lock);
	tawc_seq_write_end(&g_action_lock, s, w);
}

void tawc_sigshadow_reset(void)
{
	for (int k = 0; k < TAWC_SIGSHADOW_TIDS; k++)
		__atomic_store_n(&g_blocked[k], 0, __ATOMIC_RELAXED);
	static const uint32_t zero[ACTION_WORDS];
	tawc_sigshadow_action_set(zero);
}
