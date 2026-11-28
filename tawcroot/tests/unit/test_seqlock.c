/* Unit tests for include/seqlock.h: a fork while a writer holds the
 * lock must not leave the child spinning, and a CLONE_VM child must
 * still wait for the live writer instead of "repairing" it. */

#define _GNU_SOURCE
#include <cleat/test.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "seqlock.h"

static uint32_t g_data[2], g_stage[2];
static struct tawc_seqlock g_lock = { .data = g_data, .stage = g_stage, .n = 2 };

static void setup(uint32_t a, uint32_t b)
{
	tawc_seq_init();
	uint32_t v[2] = { a, b };
	tawc_seq_write_end(&g_lock, tawc_seq_write_begin(&g_lock), v);
}

/* Fork now; the child reads (and, with `write`, then writes) the lock
 * and exits 0 iff it read `a, b`. Returns the child's wait status. */
static int fork_and_read(uint32_t a, uint32_t b, int write,
			 void (*parent_then)(void))
{
	pid_t pid = fork();
	if (pid == 0) {
		alarm(5);
		uint32_t got[2];
		if (write) {
			uint32_t s = tawc_seq_write_begin(&g_lock);
			uint32_t v[2] = { 7, 8 };
			tawc_seq_write_end(&g_lock, s, v);
			a = 7;
			b = 8;
		}
		tawc_seq_read(&g_lock, got);
		_exit(got[0] == a && got[1] == b ? 0 : 1);
	}
	if (parent_then) parent_then();
	int st = 0;
	waitpid(pid, &st, 0);
	return st;
}

static uint32_t g_held;
static void finish_write(void)
{
	uint32_t v[2] = { 3, 4 };
	tawc_seq_write_end(&g_lock, g_held, v);
}

/* Forked before the writer stored anything: the child keeps the old
 * data, as if the fork came first. */
test(seqlock_fork_during_write_keeps_old_data)
{
	setup(1, 2);
	g_held = tawc_seq_write_begin(&g_lock);
	int st = fork_and_read(1, 2, 0, finish_write);
	test_true(WIFEXITED(st));
	test_int_eq(WEXITSTATUS(st), 0);
	uint32_t got[2];
	tawc_seq_read(&g_lock, got);
	test_int_eq(got[0], 3);
}

/* Forked after the new data was staged, mid-copy: the child finishes
 * the write. */
test(seqlock_fork_mid_copy_finishes_write)
{
	setup(1, 2);
	g_held = tawc_seq_write_begin(&g_lock);
	g_stage[0] = 3;
	g_stage[1] = 4;
	__atomic_store_n(&g_lock.staged, g_held + 1, __ATOMIC_RELEASE);
	g_data[0] = 3;  /* torn: [1] still old */
	int st = fork_and_read(3, 4, 0, finish_write);
	test_true(WIFEXITED(st));
	test_int_eq(WEXITSTATUS(st), 0);
}

/* A writer in the child gets the lock too. */
test(seqlock_fork_during_write_child_can_write)
{
	setup(1, 2);
	g_held = tawc_seq_write_begin(&g_lock);
	int st = fork_and_read(0, 0, 1, finish_write);
	test_true(WIFEXITED(st));
	test_int_eq(WEXITSTATUS(st), 0);
}

/* A CLONE_VM child shares the live writer: it waits for it. */
static uint32_t g_vm_got[2];
static int vm_child(void *arg)
{
	(void)arg;
	tawc_seq_read(&g_lock, g_vm_got);
	return 0;
}

test(seqlock_clone_vm_child_waits_for_writer)
{
	setup(1, 2);
	g_held = tawc_seq_write_begin(&g_lock);
	size_t sz = 64 * 1024;
	char *stack = mmap(NULL, sz, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	test_true(stack != MAP_FAILED);
	memset(g_vm_got, 0, sizeof g_vm_got);
	pid_t pid = clone(vm_child, stack + sz, CLONE_VM | SIGCHLD, NULL);
	test_true(pid > 0);
	struct timespec ts = { 0, 100 * 1000 * 1000 };
	nanosleep(&ts, NULL);
	finish_write();
	int st = 0;
	test_int_eq(waitpid(pid, &st, 0), pid);
	test_int_eq(g_vm_got[0], 3);
	test_int_eq(g_vm_got[1], 4);
	test_int_eq(g_lock.seq, g_held + 2);
	munmap(stack, sz);
}
