/* See include/signal_shadow.h.
 *
 * Async-signal-safe by construction: only __atomic_* builtins (which
 * we _Static_assert below are lock-free for our widths, so the
 * compiler emits inline ops, never a libgcc outline call that may
 * take a mutex). No malloc, no syscalls, no libc calls.
 *
 * # Threading model
 *
 * Per-thread "blocked" — open-address table indexed by hash(tid) %
 * N_SLOTS, linear probing. A slot has (tid, blocked); slot states are
 *
 *   tid ==  0  → empty   (probe stops, slot is claimable)
 *   tid == -1  → tombstone (probe continues, slot is reclaimable)
 *   tid  >  0  → live    (probe checks match)
 *
 * Get scans probes; if it hits a matching tid it returns the bit, if
 * it hits an empty slot it returns 0 (default unblocked), tombstones
 * are skipped, walking the whole table without a match returns 0.
 * Set scans the same way: matching tid → update bit; tombstone →
 * remember and continue (reclaim if no match found); empty → only
 * CAS-claim if blocked=1 (or claim the remembered tombstone instead);
 * end-of-table → claim tombstone if any, else trap (table full of
 * distinct active tids).
 *
 * Single-writer-per-tid invariant: tawc_sigshadow_blocked_set and
 * tawc_sigshadow_blocked_clear are only called by the trapping thread
 * for its own tid (set from handle_rt_sigprocmask, clear from
 * handle_exit) with SIGSYS masked (no SA_NODEFER). Two writers can
 * never have the same tid in production, so the same-tid update path
 * needs no CAS — a plain atomic store is enough. Different-tid
 * concurrency is real and handled via the CAS-claim spin (for both
 * empty-slot and tombstone claims).
 *
 * Overflow handling: if N_SLOTS distinct tids hold blocked=1
 * simultaneously and a new tid wants to block, set() __builtin_trap()s
 * (SIGILL). Silently dropping the update would leave the guest with
 * a wrong shadow mask and no diagnostic; a hard crash points at the
 * exact line and tells us to bump N_SLOTS.
 *
 * TID-reuse race: closed by the exit-side hook. handle_exit calls
 * blocked_clear(gettid()) before forwarding the syscall, so a tid's
 * slot is tombstoned the moment its thread exits. A subsequent thread
 * reusing that tid hits no stale state (tombstones probe-skip, so
 * blocked_get returns the default 0). The only remaining gap is
 * involuntary thread death (thread killed by SIGKILL from another
 * thread, or by a fatal signal that bypasses exit(2)) — uncommon, and
 * the failure mode is the same one-shot wrong-mask read documented
 * before. Voluntary thread teardown via pthread_exit / thread-fn
 * return goes through exit(2). exit_group is not hooked: it kills
 * every thread and the OS reclaims everything, so per-slot cleanup
 * would be wasted work.
 *
 * Process-global sigaction: a seqlock (seqlock.h).
 *
 * The "guest ever set sigaction" flag is omitted on purpose: an
 * unset shadow is BSS-zero, and a kernel SIG_DFL action is also all
 * zeros, so callers see the right thing without a separate bit.
 */

#include <stddef.h>
#include <stdint.h>

#include "seqlock.h"
#include "signal_shadow.h"
#include "tawc_string.h"

/* If any of these widths ever require a libgcc outline atomic call
 * (e.g. on a 32-bit ARM port where 8-byte CAS isn't lock-free), the
 * outline implementation may take a process-global mutex — which
 * isn't async-signal-safe and would deadlock the SIGSYS handler.
 * Fail the build loud the day someone moves us to such an ABI. */
_Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0),
	       "uint32_t atomics must be lock-free for AS-safety");
_Static_assert(__atomic_always_lock_free(sizeof(int), 0),
	       "int atomics must be lock-free for AS-safety");
_Static_assert(__atomic_always_lock_free(1, 0),
	       "byte atomics must be lock-free for AS-safety");

/* ---------- per-thread "blocked" shadow ---------- */

#define N_SLOTS    256
#define TOMBSTONE  (-1)

struct slot {
	int tid;        /* 0 = empty, -1 = tombstone, >0 = live */
	uint8_t blocked;
	uint8_t _pad[3];
};

static struct slot g_slots[N_SLOTS];

static unsigned slot_hash(int tid)
{
	/* Multiplicative hash + linear probe. With N_SLOTS a power of
	 * two the low bits are a bijection of tid's low bits, so the
	 * collision structure equals plain tid % N_SLOTS — the multiply
	 * just decorrelates probe sequences for stride-y tid patterns.
	 * Robustness, not security — tids aren't adversarial. */
	uint32_t u = (uint32_t)tid;
	u *= 2654435761u;
	return u % N_SLOTS;
}

int tawc_sigshadow_blocked_get(int tid)
{
	if (tid <= 0) return 0;
	unsigned start = slot_hash(tid);
	for (unsigned i = 0; i < N_SLOTS; i++) {
		unsigned k = (start + i) % N_SLOTS;
		int slot_tid = __atomic_load_n(&g_slots[k].tid, __ATOMIC_ACQUIRE);
		if (slot_tid == tid)
			return __atomic_load_n(&g_slots[k].blocked,
					      __ATOMIC_RELAXED);
		if (slot_tid == 0)
			return 0;  /* probe-stop on empty slot */
		/* tombstone (-1) or live-mismatch: keep probing */
	}
	return 0;  /* table full, no match */
}

/* Try to convert a slot from `from` to (tid, blocked). On success returns 1.
 * On failure (CAS lost): if a concurrent writer claimed it for OUR tid
 * (impossible under single-writer-per-tid in production, but harmless to
 * accept), publish the bit and return 1; otherwise return 0 so the caller
 * keeps probing.
 *
 * Note: there's a brief window between the tid CAS and the blocked store
 * where a cross-thread reader doing blocked_get(tid) on the just-published
 * tid could observe the previous occupant's blocked bit (post-clear: 0;
 * post-set-by-other: stale). Benign in production because the only
 * blocked_get caller (handle_rt_sigprocmask) reads its own tid, which
 * program-order coherence makes a non-issue. The blocked store stays
 * RELAXED because of that invariant; if cross-tid reads ever become a
 * real call site, this needs to be RELEASE (or paired with a fence). */
static int try_claim_slot(unsigned k, int from, int tid, uint8_t v)
{
	int expected = from;
	if (__atomic_compare_exchange_n(&g_slots[k].tid, &expected, tid,
					0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&g_slots[k].blocked, v, __ATOMIC_RELAXED);
		return 1;
	}
	if (expected == tid) {
		__atomic_store_n(&g_slots[k].blocked, v, __ATOMIC_RELAXED);
		return 1;
	}
	return 0;
}

void tawc_sigshadow_blocked_set(int tid, int blocked)
{
	if (tid <= 0) return;
	uint8_t v = blocked ? 1 : 0;
	unsigned start = slot_hash(tid);
	int      tomb_seen = 0;
	unsigned tomb_k    = 0;
	for (unsigned i = 0; i < N_SLOTS; i++) {
		unsigned k = (start + i) % N_SLOTS;
		int slot_tid = __atomic_load_n(&g_slots[k].tid, __ATOMIC_ACQUIRE);
		if (slot_tid == tid) {
			__atomic_store_n(&g_slots[k].blocked, v,
					 __ATOMIC_RELAXED);
			return;
		}
		if (slot_tid == TOMBSTONE) {
			if (!tomb_seen) { tomb_seen = 1; tomb_k = k; }
			continue;
		}
		if (slot_tid == 0) {
			/* Don't claim a slot just to record blocked=0:
			 * absent slot already reads as unblocked (the
			 * kernel default), so set(_, 0) on a tid we've
			 * never seen is a no-op. This caps slot pressure
			 * at "threads currently with SIGSYS blocked",
			 * not "threads that ever called sigprocmask". */
			if (!blocked) return;
			/* Prefer reclaiming a tombstone we already passed:
			 * keeps the table densely packed and bounds the
			 * cost of future probes through tombstone runs. */
			if (tomb_seen &&
			    try_claim_slot(tomb_k, TOMBSTONE, tid, v))
				return;
			if (try_claim_slot(k, 0, tid, v))
				return;
			/* Lost the CAS to a concurrent setter for a
			 * different tid. Keep probing; if there's a
			 * tombstone we noticed we'll fall back to it
			 * after exhausting the live-tid scan. */
		}
	}
	/* Walked the full table without finding our tid or a usable
	 * empty. If we passed a tombstone, reclaim it now. */
	if (blocked && tomb_seen &&
	    try_claim_slot(tomb_k, TOMBSTONE, tid, v))
		return;
	if (!blocked) return;
	/* Table is full of distinct concurrently-blocked tids. With
	 * blocked=0 sets no longer claiming slots and tombstones
	 * reclaimed on overflow, hitting this means N_SLOTS guest
	 * threads have SIGSYS *actively* blocked at the same time —
	 * well outside any realistic workload. We don't silently drop
	 * the update because that produces a wrong-mask read for the
	 * affected thread with no signal to the user. __builtin_trap()
	 * lands as SIGILL on the trapping thread, so the failure is
	 * visible in logcat / a coredump pointing at this line; the
	 * fix is bumping N_SLOTS or moving to a growable backing
	 * store.
	 *
	 * Pedantic edge: we only remember the *first* tombstone we
	 * passed (tomb_k). If that tomb was reclaimed by another writer
	 * for a different tid before we finished our walk, and a later
	 * tomb existed, we trap even though the table technically has
	 * room. Requires N_SLOTS distinct concurrently-blocking tids
	 * AND a multi-way tomb-claim race — well below "any realistic
	 * workload" already. Tracking every passed tomb wouldn't make
	 * a measurable difference. */
	__builtin_trap();
}

/* Single-writer-per-tid: only the dying thread itself clears its own
 * slot (handle_exit on the trapping thread). Concurrent readers / other-tid
 * writers are safe — tombstones probe-skip on get and are reclaim-targets
 * on set. We don't bother CAS-ing the tid swap: under the invariant nobody
 * else is touching this slot's tid value while we own it. */
void tawc_sigshadow_blocked_clear(int tid)
{
	if (tid <= 0) return;
	unsigned start = slot_hash(tid);
	for (unsigned i = 0; i < N_SLOTS; i++) {
		unsigned k = (start + i) % N_SLOTS;
		int slot_tid = __atomic_load_n(&g_slots[k].tid, __ATOMIC_ACQUIRE);
		if (slot_tid == tid) {
			__atomic_store_n(&g_slots[k].blocked, 0,
					 __ATOMIC_RELAXED);
			__atomic_store_n(&g_slots[k].tid, TOMBSTONE,
					 __ATOMIC_RELEASE);
			return;
		}
		if (slot_tid == 0)
			return;  /* not present */
		/* tombstone: keep probing */
	}
	/* Walked the whole table without finding our tid — already
	 * absent, nothing to do. */
}

/* ---------- process-global sigaction shadow ---------- */

#define ACTION_WORDS (TAWC_KERN_SIGACTION_SIZE / sizeof(uint32_t))

static uint32_t g_action_seq;
static uint32_t g_action[ACTION_WORDS];

void tawc_sigshadow_action_get(void *out)
{
	uint32_t w[ACTION_WORDS];
	tawc_seq_read(&g_action_seq, w, g_action, ACTION_WORDS);
	memcpy(out, w, sizeof w);
}

void tawc_sigshadow_action_set(const void *in)
{
	uint32_t w[ACTION_WORDS];
	memcpy(w, in, sizeof w);
	uint32_t s = tawc_seq_write_begin(&g_action_seq);
	tawc_seq_write_end(&g_action_seq, s, g_action, w, ACTION_WORDS);
}

void tawc_sigshadow_reset(void)
{
	for (unsigned i = 0; i < N_SLOTS; i++) {
		__atomic_store_n(&g_slots[i].tid, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&g_slots[i].blocked, 0, __ATOMIC_RELAXED);
	}
	static const uint32_t zero[ACTION_WORDS];
	tawc_sigshadow_action_set(zero);
}

unsigned tawc_sigshadow_capacity(void)
{
	return N_SLOTS;
}
