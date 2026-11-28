/* See include/sigalt.h.
 *
 * Slot state is one byte: free, claiming (CAS-claimed from free), live
 * (published once its tid and guest values are stored), or retired. A
 * slot's recorded guest values are only ever written by the thread
 * whose altstack it is. A live slot's owner is normally found from the
 * kernel's view (ss_sp inside the slab), which survives a fork child's
 * new tid.
 *
 * Every slot is tagged with the tid that claimed or retired it, for
 * two cases where the kernel's view loses the slot (and the tid is the
 * only way back to it):
 *   - Retired: the thread swapped away from the slot while its handler
 *     frame still sat on it. Freed at the thread's next commit or
 *     exit(2), when it is off the slot.
 *   - A fallback claimed inside a guest SS_AUTODISARM handler (the
 *     kernel disarmed the guest's altstack, so the trap reads as "no
 *     altstack"). The guest handler's sigreturn puts its own altstack
 *     back over ours; the next such trap reuses the slot, and exit(2)
 *     frees it.
 * A reused tid freeing a dead thread's tagged slot is harmless.
 *
 * Known leaks, all bounded by the exhaustion fallback: a thread killed
 * without exit(2); other threads' slots in a fork child; a slot claimed
 * by sigaltstack() inside an SS_AUTODISARM handler (the kernel drops
 * that setting when the handler returns). A CLONE_VM|CLONE_VFORK child
 * that replaces an inherited substituted stack frees the parent's slot
 * under it — accepted; nothing known does this. Same for a guest
 * SS_AUTODISARM handler, running on a substituted slot, that replaces
 * its altstack twice: the second commit frees the slot under it. */

#include <stddef.h>
#include <stdint.h>

#include "errno_neg.h"
#include "raw_sys.h"
#include "sigalt.h"

#ifndef SS_AUTODISARM
# define SS_AUTODISARM (1U << 31)
#endif

_Static_assert(__atomic_always_lock_free(1, 0),
	       "byte atomics must be lock-free for AS-safety");

static unsigned char g_slab[TAWC_SIGALT_SLOTS][TAWC_SIGALT_SLOT]
	__attribute__((aligned(16)));
/* SLOT_FREE is 0 so that zeroing the byte frees the slot — the exit
 * path hands it to tawcroot_raw_syscall_off_stack to do just that. */
enum { SLOT_FREE, SLOT_LIVE, SLOT_RETIRED, SLOT_CLAIMING };
static uint8_t g_busy[TAWC_SIGALT_SLOTS];
static int g_tid[TAWC_SIGALT_SLOTS];   /* claimer, or retirer */
static struct { void *sp; size_t size; } g_guest[TAWC_SIGALT_SLOTS];

long tawc_sigalt_apply_kernel(const stack_t *ss)
{
	return tawcroot_raw_syscall_off_stack(TAWC_SYS_sigaltstack,
					      (long)ss, 0, NULL);
}

static int slot_of(const stack_t *ss)
{
	uintptr_t p = (uintptr_t)ss->ss_sp, base = (uintptr_t)g_slab;
	if (!ss->ss_size || p < base || p >= base + sizeof g_slab)
		return -1;
	return (int)((p - base) / TAWC_SIGALT_SLOT);
}

int tawc_sigalt_is_slab(const void *p)
{
	stack_t ss = { .ss_sp = (void *)(uintptr_t)p, .ss_size = 1 };
	return slot_of(&ss) >= 0;
}

/* kernel on_sig_stack() */
static int on_stack(const stack_t *cur, uintptr_t sp)
{
	if ((unsigned)cur->ss_flags & SS_AUTODISARM) return 0;
	uintptr_t base = (uintptr_t)cur->ss_sp;
	return sp > base && sp - base <= cur->ss_size;
}

/* A slot recorded with guest size 0 is a fallback: the guest has no
 * altstack, we keep one so our SIGSYS frame never needs its stack. */
static int is_fallback(int k)
{
	return k >= 0 && g_guest[k].size == 0;
}

long tawc_sigalt_check(const stack_t *cur, uintptr_t guest_sp,
		       const stack_t *new_ss, stack_t *old)
{
	int k = slot_of(cur);
	int on = !is_fallback(k) && on_stack(cur, guest_sp);
	if (new_ss) {
		if (on) return TAWC_EPERM;
		unsigned mode = (unsigned)new_ss->ss_flags & ~SS_AUTODISARM;
		if (mode != SS_DISABLE && mode != SS_ONSTACK && mode != 0)
			return TAWC_EINVAL;
		if (mode != SS_DISABLE &&
		    new_ss->ss_size < TAWC_SIGALT_KERN_MIN)
			return TAWC_ENOMEM;
	}
	if (old) {
		old->ss_sp   = k >= 0 ? g_guest[k].sp   : cur->ss_sp;
		old->ss_size = k >= 0 ? g_guest[k].size : cur->ss_size;
		old->ss_flags = (int)
			((old->ss_size ? (on ? SS_ONSTACK : 0) : SS_DISABLE) |
			 ((unsigned)cur->ss_flags & SS_AUTODISARM));
	}
	return 0;
}

/* Claimed but not yet LIVE: no other thread's tid lookup can see it
 * until slot_publish, after its tid and guest values are stored. */
static int slot_claim(int tid)
{
	for (int k = 0; k < TAWC_SIGALT_SLOTS; k++) {
		uint8_t expected = SLOT_FREE;
		if (__atomic_compare_exchange_n(&g_busy[k], &expected,
						SLOT_CLAIMING, 0,
						__ATOMIC_ACQ_REL,
						__ATOMIC_RELAXED)) {
			__atomic_store_n(&g_tid[k], tid, __ATOMIC_RELAXED);
			return k;
		}
	}
	return -1;
}

static void slot_publish(int k)
{
	__atomic_store_n(&g_busy[k], SLOT_LIVE, __ATOMIC_RELEASE);
}

static void slot_release(int k)
{
	__atomic_store_n(&g_busy[k], SLOT_FREE, __ATOMIC_RELEASE);
}

static void slot_retire(int k, int tid)
{
	__atomic_store_n(&g_tid[k], tid, __ATOMIC_RELAXED);
	__atomic_store_n(&g_busy[k], SLOT_RETIRED, __ATOMIC_RELEASE);
}

static int tagged(int k, int state, int tid)
{
	return __atomic_load_n(&g_busy[k], __ATOMIC_ACQUIRE) == state &&
	       __atomic_load_n(&g_tid[k], __ATOMIC_RELAXED) == tid;
}

static void reclaim_retired(int tid)
{
	for (int k = 0; k < TAWC_SIGALT_SLOTS; k++)
		if (tagged(k, SLOT_RETIRED, tid)) slot_release(k);
}

/* A live fallback `tid` claimed but the kernel no longer names. Only
 * `tid` changes a slot tagged LIVE with it, so its guest values are
 * stable once tagged() holds. */
static int lost_fallback(int tid, int except)
{
	for (int k = 0; k < TAWC_SIGALT_SLOTS; k++)
		if (k != except && tagged(k, SLOT_LIVE, tid) && is_fallback(k))
			return k;
	return -1;
}

/* Install `new_ss` via `apply` and mirror it into `cur`. A stack under
 * the floor, or none at all (SS_DISABLE), is backed by a slab slot: the
 * thread's current one if it has one, else a fresh claim. With the
 * slab exhausted the guest's request goes in as-is. SS_AUTODISARM is
 * kept on the slot so the kernel's disarm/re-arm and the guest's
 * readback stay as they would be on the guest's own stack. */
static long install(stack_t *cur, const stack_t *new_ss, int tid,
		    tawc_sigalt_apply_fn apply)
{
	int k_old = slot_of(cur);
	int k_new = -1;
	unsigned mode = (unsigned)new_ss->ss_flags & ~SS_AUTODISARM;
	int disable = mode == SS_DISABLE;
	stack_t next = *new_ss;

	if (disable || new_ss->ss_size < TAWC_SIGALT_MIN) {
		k_new = k_old >= 0 ? k_old : slot_claim(tid);
		if (k_new >= 0) {
			next.ss_sp    = g_slab[k_new];
			next.ss_size  = TAWC_SIGALT_SLOT;
			next.ss_flags = (int)
				((unsigned)new_ss->ss_flags & SS_AUTODISARM);
		} else if (disable) {
			next.ss_sp = NULL;
			next.ss_size = 0;
		}
	}
	long r = apply(&next);
	if (r < 0) {
		if (k_new >= 0 && k_new != k_old) slot_release(k_new);
		return r;
	}
	if (k_new >= 0) {
		g_guest[k_new].sp   = disable ? NULL : new_ss->ss_sp;
		g_guest[k_new].size = disable ? 0 : new_ss->ss_size;
		if (k_new != k_old) slot_publish(k_new);
	}
	*cur = next;
	if (k_old >= 0 && k_old != k_new)
		slot_retire(k_old, tid);
	return 0;
}

long tawc_sigalt_commit(stack_t *cur, const stack_t *new_ss, int tid,
			tawc_sigalt_apply_fn apply)
{
	reclaim_retired(tid);
	return install(cur, new_ss, tid, apply);
}

void tawc_sigalt_ensure(stack_t *cur, tawc_sigalt_apply_fn apply)
{
	if (cur->ss_size && !((unsigned)cur->ss_flags & SS_DISABLE))
		return;
	int tid = (int)TAWC_RAW(TAWC_SYS_gettid, 0, 0, 0, 0, 0, 0);
	int k = lost_fallback(tid, -1);
	if (k >= 0) {
		stack_t next = { .ss_sp = g_slab[k], .ss_size = TAWC_SIGALT_SLOT };
		if (apply(&next) == 0) *cur = next;
		return;
	}
	static const stack_t none = { .ss_flags = SS_DISABLE };
	(void)install(cur, &none, tid, apply);
}

uint8_t *tawc_sigalt_thread_exit(const stack_t *cur, int tid)
{
	reclaim_retired(tid);
	int k = slot_of(cur);
	for (int lost; (lost = lost_fallback(tid, k)) >= 0;)
		slot_release(lost);
	return k >= 0 ? &g_busy[k] : NULL;
}

void tawc_sigalt_reset(void)
{
	for (int k = 0; k < TAWC_SIGALT_SLOTS; k++)
		slot_release(k);
}
