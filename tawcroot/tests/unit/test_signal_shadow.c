/* Unit tests for signal_shadow.c. The seqlock under the action shadow
 * is shared with identity.c and stress-tested there. */

#include <cleat/test.h>
#include <pthread.h>
#include <string.h>

#include "signal_shadow.h"

test(sigshadow_blocked_set_get_clear)
{
	tawc_sigshadow_reset();
	test_int_eq(tawc_sigshadow_blocked_get(1234), 0);
	tawc_sigshadow_blocked_set(1234, 1);
	tawc_sigshadow_blocked_set(1234, 1);
	tawc_sigshadow_blocked_set(77, 1);
	test_int_eq(tawc_sigshadow_blocked_get(1234), 1);
	test_int_eq(tawc_sigshadow_blocked_get(77), 1);
	test_int_eq(tawc_sigshadow_blocked_get(78), 0);
	tawc_sigshadow_blocked_set(1234, 0);
	test_int_eq(tawc_sigshadow_blocked_get(1234), 0);
	test_int_eq(tawc_sigshadow_blocked_get(77), 1);
	/* Not a tid. */
	tawc_sigshadow_blocked_set(0, 1);
	tawc_sigshadow_blocked_set(-5, 1);
	test_int_eq(tawc_sigshadow_blocked_get(0), 0);
	test_int_eq(tawc_sigshadow_blocked_get(-5), 0);
}

/* A full table drops new entries (vfork children that exec never
 * clear theirs); freed slots are reused. */
test(sigshadow_blocked_full_table_drops)
{
	tawc_sigshadow_reset();
	for (int i = 1; i <= TAWC_SIGSHADOW_TIDS; i++)
		tawc_sigshadow_blocked_set(i, 1);
	tawc_sigshadow_blocked_set(100000, 1);
	test_int_eq(tawc_sigshadow_blocked_get(100000), 0);
	test_int_eq(tawc_sigshadow_blocked_get(TAWC_SIGSHADOW_TIDS), 1);
	tawc_sigshadow_blocked_set(5, 0);
	tawc_sigshadow_blocked_set(100000, 1);
	test_int_eq(tawc_sigshadow_blocked_get(100000), 1);
	tawc_sigshadow_reset();
}

#define BLOCKED_THREADS 16
#define BLOCKED_ITERS   20000

static void *blocked_worker(void *p)
{
	int tid = (int)(long)p;
	for (int i = 0; i < BLOCKED_ITERS; i++) {
		tawc_sigshadow_blocked_set(tid, i & 1);
		if (tawc_sigshadow_blocked_get(tid) != (i & 1))
			return (void *)1;
	}
	return NULL;
}

test(sigshadow_blocked_threads_isolated)
{
	tawc_sigshadow_reset();
	pthread_t ts[BLOCKED_THREADS];
	for (int i = 0; i < BLOCKED_THREADS; i++)
		test_int_eq(pthread_create(&ts[i], NULL, blocked_worker,
					   (void *)(long)(1000 + i)), 0);
	for (int i = 0; i < BLOCKED_THREADS; i++) {
		void *r;
		pthread_join(ts[i], &r);
		test_null(r);
		int last = (BLOCKED_ITERS - 1) & 1;
		test_int_eq(tawc_sigshadow_blocked_get(1000 + i), last);
	}
	tawc_sigshadow_reset();
}

test(sigshadow_action_round_trip)
{
	tawc_sigshadow_reset();
	unsigned char buf[TAWC_KERN_SIGACTION_SIZE];
	memset(buf, 0xaa, sizeof buf);
	tawc_sigshadow_action_get(buf);
	for (size_t i = 0; i < sizeof buf; i++) test_int_eq(buf[i], 0);

	unsigned char in[TAWC_KERN_SIGACTION_SIZE];
	for (size_t i = 0; i < sizeof in; i++) in[i] = (unsigned char)i;
	tawc_sigshadow_action_set(in);
	tawc_sigshadow_action_get(buf);
	test_true(memcmp(buf, in, sizeof in) == 0);
	tawc_sigshadow_reset();
}
