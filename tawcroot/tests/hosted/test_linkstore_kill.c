/* Hardlink-emulation kill matrix (hosted layer).
 *
 * The crash-safety proof from notes/tawcroot/link-emulation.md:
 * for every mutation (ADD / DEL / NEW / CLOBBER), run the op in a
 * forked child whose raw-syscall hook _exit()s the process just
 * before its k-th syscall that can change on-disk state — for every k
 * until the op completes (killing before a read-only syscall leaves
 * the same disk state as killing before the next mutating one) — then
 * repair in the parent and assert the store invariants:
 *
 *   - the intent slot is empty after recovery;
 *   - no guest name dangles (a token symlink whose object is gone);
 *   - every sidecar count is >= the number of live referrers
 *     (monotone invariant: leaks allowed, deficits never);
 *   - content is intact through every surviving name.
 *
 * Recovery itself is also killed at every syscall j and re-run (it
 * must be idempotent), and the store-keyed discriminators are checked
 * against lock-free guest renames landing between crash and repair —
 * in particular the fully-published-NEW crash followed by a rename of
 * the destination (recovery must never recreate a name from a
 * recorded path: that would mint a phantom referrer). */

#include <cleat/test.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hosted.h"
#include "../integration/rootfs_helpers.h"

#include "dispatch.h"
#include "errno_neg.h"
#include "linkstore.h"
#include "path.h"
#include "sysnr.h"

#include "linkstore_fixture.h"

/* Dispatch a syscall through the real handler, no cleat asserts (used
 * inside forked children where a failed assert can't propagate). */
static long sys(long nr, long a, long b, long c, long d, long e, long f)
{
	tawcroot_handler_fn fn = tawcroot_dispatch_get((int)nr);
	if (!fn) return TAWC_ENOSYS;
	tawcroot_syscall_args args = {
		.nr = nr, .a = a, .b = b, .c = c, .d = d, .e = e, .f = f,
	};
	return fn(&args, NULL);
}

/* Can this raw syscall change on-disk state? Conservative: anything
 * not known read-only counts, so a new syscall only adds kill points. */
static bool mutates_disk(long nr, const long args[6])
{
	switch (nr) {
	case TAWC_SYS_gettid: case TAWC_SYS_getpid:
	case TAWC_SYS_process_vm_readv: case TAWC_SYS_process_vm_writev:
	case TAWC_SYS_readlinkat: case TAWC_SYS_fstatat: case TAWC_SYS_fstat:
	case TAWC_SYS_statx: case TAWC_SYS_read: case TAWC_SYS_lseek:
	case TAWC_SYS_getdents64: case TAWC_SYS_close: case TAWC_SYS_fcntl:
	case TAWC_SYS_futex: case TAWC_SYS_clock_gettime:
		return false;
	case TAWC_SYS_openat:
		return (args[2] & (O_CREAT | O_TRUNC | O_TMPFILE)) != 0;
	}
	return true;
}

/* Child-side hook: EPERM the host linkat (the SELinux denial,
 * uncounted), _exit(9) just before the kill_at-th mutating syscall. */
static int g_kill_at;
static int g_seen;
static bool kill_hook(long nr, const long args[6], long *ret)
{
	if (nr == TAWC_SYS_linkat) { *ret = TAWC_EPERM; return true; }
	if (g_kill_at > 0 && mutates_disk(nr, args) &&
	    ++g_seen >= g_kill_at)
		_exit(9);
	return false;
}

/* Fork `fn(arg)`; exit code 0 = completed, 9 = killed at k, 7 = the
 * op returned an unexpected error. Returns the child's exit code. */
static int run_killed(TestCtx *test_ctx, int kill_at,
		      long (*fn)(void *), void *arg)
{
	pid_t pid = fork();
	test_true(pid >= 0);
	if (pid == 0) {
		g_kill_at = kill_at;
		g_seen = 0;
		tawcroot_test_raw_hook = kill_hook;
		long rv = fn(arg);
		_exit(rv == 0 ? 0 : 7);
	}
	int st = 0;
	test_true(waitpid(pid, &st, 0) == pid);
	test_true(WIFEXITED(st));
	return WEXITSTATUS(st);
}

/* ------------------------------------------------------------------ */
/* Invariant checker (parent side, libc introspection)                 */

/* Read the token out of a host-path symlink; returns 1 + fills tok. */
static int host_token(const char *hpath, char *tok, size_t cap)
{
	char t[64];
	ssize_t n = readlink(hpath, t, sizeof t - 1);
	if (n <= 0) return 0;
	t[n] = 0;
	const char *p;
	if (!tawcroot_link_target_is_token(t, &p)) return 0;
	snprintf(tok, cap, "%s", p);
	return 1;
}

/* Assert the store + guest-tree invariants for a set of candidate
 * guest names. `content` is what every live cluster member must read
 * back through the handlers. */
static void assert_invariants_ex(TestCtx *test_ctx, th_view *v,
				 const char *content,
				 const char *const *names, int n_names,
				 int allow_strands)
{
	char p[4600];

	/* Intent slot empty. */
	snprintf(p, sizeof p, "%s/intent", g_store);
	test_int_eq(access(p, F_OK), -1);

	/* No sidecar outlives its object: a recycled inode's NEW would
	 * inherit the stale count. */
	snprintf(p, sizeof p, "%s/link", g_store);
	DIR *d = opendir(p);
	for (struct dirent *e; d && (e = readdir(d));) {
		size_t l = strlen(e->d_name);
		if (l < 5 || strcmp(e->d_name + l - 4, ".cnt") != 0) continue;
		char op[4600];
		snprintf(op, sizeof op, "%s/link/%.*s", g_store,
			 (int)(l - 4), e->d_name);
		struct stat ost;
		test_int_eq(lstat(op, &ost), 0);
	}
	if (d) closedir(d);

	for (int i = 0; i < n_names; i++) {
		snprintf(p, sizeof p, "%s%s", v->root, names[i]);
		char tok[64];
		if (!host_token(p, tok, sizeof tok)) continue;

		/* Token name → object must exist (no dangling names).
		 * Exception, only when guest renames raced the crash
		 * window: a moved rollback symlink is a content-safe
		 * strand the plan accepts — the data never left the
		 * source. */
		char op[4600];
		snprintf(op, sizeof op, "%s/link/%s", g_store, tok);
		struct stat ost;
		if (stat(op, &ost) != 0) {
			test_true(allow_strands);
			continue;
		}

		/* Referrer count for this token across the candidates. */
		int refs = 0;
		for (int j = 0; j < n_names; j++) {
			char q[4600], tk2[64];
			snprintf(q, sizeof q, "%s%s", v->root, names[j]);
			if (host_token(q, tk2, sizeof tk2) &&
			    strcmp(tk2, tok) == 0)
				refs++;
		}

		/* Sidecar count (if parseable) >= live referrers. */
		char cp[4600];
		snprintf(cp, sizeof cp, "%s/link/%s.cnt", g_store, tok);
		FILE *fp = fopen(cp, "r");
		if (fp) {
			unsigned long cnt = 0;
			if (fscanf(fp, "%lu", &cnt) == 1)
				test_true(cnt >= (unsigned long)refs);
			fclose(fp);
		}

		/* Content intact through the guest name. */
		long fd = sys(TAWC_SYS_openat, AT_FDCWD, (long)names[i],
			      O_RDONLY, 0, 0, 0);
		test_true(fd >= 0);
		char buf[128] = {0};
		test_true(read((int)fd, buf, sizeof buf - 1) >= 0);
		close((int)fd);
		test_str_eq(buf, content);
	}
}

static void assert_invariants(TestCtx *test_ctx, th_view *v,
			      const char *content,
			      const char *const *names, int n_names)
{
	assert_invariants_ex(test_ctx, v, content, names, n_names, 0);
}

/* Kill recovery at syscall j, repeatedly, until a run completes —
 * verifies recovery is idempotent under its own crashes. */
static long recover_op(void *arg)
{
	(void)arg;
	return tawcroot_linkstore_recover_now();
}

/* With no intent record, recovery's syscall sequence depends only on
 * which top-level store entries exist (a crash mid-creation leaves a
 * partial store). Returns 1 the first time a given layout is seen. */
static int new_quiet_layout(void)
{
	static unsigned seen[8];
	static int n_seen;
	static const char *const ents[] = {
		"link", "work", "tmp", "lock", "version",
	};
	unsigned sig = 0;
	char p[4600];
	for (unsigned i = 0; i < sizeof ents / sizeof *ents; i++) {
		snprintf(p, sizeof p, "%s/%s", g_store, ents[i]);
		if (access(p, F_OK) == 0) sig |= 1u << i;
	}
	DIR *d = opendir(g_store);
	if (d) {
		struct dirent *e;
		while ((e = readdir(d)))
			if (e->d_name[0] != '.') sig += 1u << 8;
		closedir(d);
	}
	for (int i = 0; i < n_seen; i++)
		if (seen[i] == sig) return 0;
	if (n_seen < (int)(sizeof seen / sizeof *seen)) seen[n_seen++] = sig;
	return 1;
}

static void recover_through_kills(TestCtx *test_ctx)
{
	/* A crash before the store was even created leaves nothing to
	 * recover (and nothing recoverable). */
	if (access(g_store, F_OK) != 0) return;
	/* Most windows leave no intent and an already-covered layout:
	 * recovery is then the same few syscalls every time, so kill it
	 * once per layout, not once per op window. */
	char ip[4600];
	snprintf(ip, sizeof ip, "%s/intent", g_store);
	if (access(ip, F_OK) != 0 && !new_quiet_layout()) {
		test_int_eq(run_killed(test_ctx, 0, recover_op, NULL), 0);
		return;
	}
	for (int j = 1; j < 200; j++) {
		int rc = run_killed(test_ctx, j, recover_op, NULL);
		if (rc == 0) return;
		test_int_eq(rc, 9);
	}
	test_true(0 && "recovery never completed");
}

/* The killed child may have CREATED the store (the parent was LATENT
 * with no fds); refresh the parent's view so token detection works
 * for the invariant checks. Ordinary session restart. */
static void reopen_store(void)
{
	tawcroot_linkstore_configure(NULL);
	tawcroot_linkstore_configure(g_store);
}

/* ------------------------------------------------------------------ */
/* Ops under test                                                      */

struct two_names { const char *a, *b; };

static long op_link(void *arg)
{
	struct two_names *tn = arg;
	return sys(TAWC_SYS_linkat, AT_FDCWD, (long)tn->a,
		   AT_FDCWD, (long)tn->b, 0, 0);
}

static long op_unlink(void *arg)
{
	return sys(TAWC_SYS_unlinkat, AT_FDCWD, (long)arg, 0, 0, 0, 0);
}

static long op_rename(void *arg)
{
	struct two_names *tn = arg;
	return sys(TAWC_SYS_renameat2, AT_FDCWD, (long)tn->a,
		   AT_FDCWD, (long)tn->b, 0, 0);
}

static void write_guest(TestCtx *test_ctx, const char *gpath,
			const char *content)
{
	long fd = sys(TAWC_SYS_openat, AT_FDCWD, (long)gpath,
		      O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
	test_true(fd >= 0);
	test_true(write((int)fd, content, strlen(content)) ==
		  (ssize_t)strlen(content));
	close((int)fd);
}

static void make_pair(TestCtx *test_ctx, const char *src, const char *dst)
{
	tawcroot_test_raw_hook = kill_hook;  /* EPERM linkat, no kill */
	g_kill_at = 0;
	g_seen = 0;
	struct two_names tn = { src, dst };
	test_int_eq(op_link(&tn), 0);
	tawcroot_test_raw_hook = NULL;
}

static int readable(const char *gpath, const char *want)
{
	long fd = sys(TAWC_SYS_openat, AT_FDCWD, (long)gpath, O_RDONLY,
		      0, 0, 0);
	if (fd < 0) return 0;
	char buf[64] = {0};
	ssize_t n = read((int)fd, buf, sizeof buf - 1);
	close((int)fd);
	return n >= 0 && (!want || strcmp(buf, want) == 0);
}

/* ------------------------------------------------------------------ */
/* Matrices                                                            */

struct kcase {
	const char *tag;
	void (*prep)(TestCtx *);
	long (*op)(void *);
	const void *arg;
	const char *content;          /* every live cluster name reads it */
	const char *names[3];
	const char *must_read[2];     /* readable in every window */
	int session_start;            /* recover by re-configuring */
	int interleave;               /* guest rename before recovery */
	int may_vanish;               /* the op removes the last name */
};

/* Kill `c->op` before each of its mutating syscalls in turn, then once
 * more letting it finish; recover and check after every window. */
static void kill_matrix(TestCtx *test_ctx, const struct kcase *c)
{
	int n_names = 0;
	while (n_names < 3 && c->names[n_names]) n_names++;
	int k = 1;
	for (; k < 300; k++) {
		th_view v;
		th_setup(&v, c->tag);
		store_setup(&v);
		c->prep(test_ctx);

		int rc = run_killed(test_ctx, k, c->op, (void *)c->arg);
		test_true(rc == 0 || rc == 9);
		int moved = c->interleave &&
			sys(TAWC_SYS_renameat2, AT_FDCWD, (long)"/run/l1",
			    AT_FDCWD, (long)"/etc/sub/moved",
			    RENAME_NOREPLACE, 0) == 0;

		if (c->session_start) {
			reopen_store();
			if (access(g_store, F_OK) == 0)
				test_int_eq((long)tawcroot_linkstore_state(),
					    (long)TAWCROOT_STORE_READY);
		} else {
			recover_through_kills(test_ctx);
			reopen_store();
		}
		assert_invariants_ex(test_ctx, &v, c->content, c->names,
				     n_names, c->interleave);

		for (int i = 0; i < 2 && c->must_read[i]; i++)
			test_true(readable(c->must_read[i], 0));
		/* The data stays reachable through some name, wherever a
		 * crash left the names (NEW's one-syscall vacancy can
		 * strand the source name). */
		int reachable = 0;
		for (int i = 0; i < n_names; i++)
			reachable |= readable(c->names[i], c->content);
		test_true(reachable || c->may_vanish);
		/* Recovery never recreates a name from a recorded path: the
		 * moved dst would come back as a phantom referrer. */
		if (moved) {
			char p[4600];
			struct stat st;
			snprintf(p, sizeof p, "%s/run/l1", v.root);
			test_int_eq(lstat(p, &st), -1);
		}

		store_teardown();
		th_teardown(&v);
		if (rc == 0) break;
	}
	test_true(k < 300);
	/* Guards the classifier: every op mutates the store several times. */
	test_true(k > 4);
}

static const struct two_names new_tn = { "/run/f", "/run/l1" };

static void prep_file(TestCtx *test_ctx)
{
	write_guest(test_ctx, "/run/f", "data\n");
}

static void prep_pair(TestCtx *test_ctx)
{
	prep_file(test_ctx);
	make_pair(test_ctx, "/run/f", "/run/l1");
}

static void prep_pair_incoming(TestCtx *test_ctx)
{
	prep_pair(test_ctx);
	write_guest(test_ctx, "/run/incoming", "incoming\n");
}

static void prep_lone_name(TestCtx *test_ctx)
{
	prep_pair(test_ctx);
	test_int_eq(sys(TAWC_SYS_unlinkat, AT_FDCWD, (long)"/run/l1",
			0, 0, 0, 0), 0);
}

static void prep_lone_l1_incoming(TestCtx *test_ctx)
{
	prep_pair_incoming(test_ctx);
	test_int_eq(sys(TAWC_SYS_unlinkat, AT_FDCWD, (long)"/run/f",
			0, 0, 0, 0), 0);
}

test(linkstore_kill_matrix_new)
{
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-new", prep_file, op_link, &new_tn, "data\n",
		{ "/run/f", "/run/l1" }, { 0 }, 0, 0 });
}

/* Session start (configure) is the recovery entry point here. */
test(linkstore_kill_matrix_new_session_start)
{
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-sess", prep_file, op_link, &new_tn, "data\n",
		{ "/run/f", "/run/l1" }, { 0 }, 1, 0 });
}

/* A lock-free guest rename of the dst between crash and recovery. */
test(linkstore_kill_then_guest_rename_interleaving)
{
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-ilv", prep_file, op_link, &new_tn, "data\n",
		{ "/run/f", "/run/l1", "/etc/sub/moved" }, { 0 }, 0, 1 });
}

/* A crashed ADD never damages the existing pair. */
test(linkstore_kill_matrix_add)
{
	static const struct two_names tn = { "/run/l1", "/run/l2" };
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-add", prep_pair, op_link, &tn, "data\n",
		{ "/run/f", "/run/l1", "/run/l2" },
		{ "/run/f", "/run/l1" }, 0, 0 });
}

test(linkstore_kill_matrix_del)
{
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-del", prep_pair, op_unlink, "/run/l1", "data\n",
		{ "/run/f", "/run/l1" }, { "/run/f" }, 0, 0 });
}

/* DEL of the last name: the object-unlink branch. */
test(linkstore_kill_matrix_del_last_name_reclaims)
{
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-dell", prep_lone_name, op_unlink, "/run/f", "data\n",
		{ "/run/f" }, { 0 }, 0, 0, 1 });
}

/* CLOBBER writes no intent: windows may overcount, never lose bytes
 * or leave a dangling name; l1 reads the old or the incoming bytes. */
test(linkstore_kill_matrix_clobber)
{
	static const struct two_names tn = { "/run/incoming", "/run/l1" };
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-clob", prep_pair_incoming, op_rename, &tn, "data\n",
		{ "/run/f", "/run/l1" }, { "/run/f", "/run/l1" }, 0, 0 });
}

/* CLOBBER of the last name: the object-unlink branch. */
test(linkstore_kill_matrix_clobber_last_name)
{
	static const struct two_names tn = { "/run/incoming", "/run/l1" };
	kill_matrix(test_ctx, &(struct kcase){
		"lsk-clobl", prep_lone_l1_incoming, op_rename, &tn, "data\n",
		{ "/run/l1" }, { "/run/l1" }, 0, 0, 1 });
}
