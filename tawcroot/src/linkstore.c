/* Hardlink-emulation store: contract in include/linkstore.h, design in
 * notes/tawcroot/link-emulation.md. Handler context: raw syscalls,
 * fixed buffers, no allocation. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

/* ------------------------------------------------------------------ */
/* State                                                               */

int    tawcroot_store_link_fd            = -1;
char   tawcroot_store_host_path[4096]    = {0};
size_t tawcroot_store_host_path_len      = 0;
unsigned long tawcroot_store_dev         = 0;

static int g_state    = TAWCROOT_STORE_OFF;
static int g_store_fd = -1;   /* store root dir (tawcroot/) */
static int g_work_fd  = -1;   /* work/ */
static int g_tmp_fd   = -1;   /* tmp/ (linkable O_TMPFILE objects) */
static int g_lock_fd  = -1;   /* lock file, O_CLOEXEC, opened lazily */

#define STORE_VERSION_SUPPORTED 1

static long store_open(void);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */

/* Kernel struct flock, LP64 (same on aarch64 and x86_64); local so
 * hosted builds don't collide with glibc's. */
struct tawc_flock {
	short l_type;
	short l_whence;
	long  l_start;
	long  l_len;
	int   l_pid;
};

static long xunlinkat(int dirfd, const char *name)
{
	return TAWC_RAW(TAWC_SYS_unlinkat, dirfd, (long)name, 0, 0, 0, 0);
}

static long xrename(int ofd, const char *o, int nfd, const char *n,
		    unsigned int flags)
{
	return TAWC_RAW(TAWC_SYS_renameat2, ofd, (long)o, nfd, (long)n,
			flags, 0);
}

static long xsymlink(const char *target, int dirfd, const char *name)
{
	return TAWC_RAW(TAWC_SYS_symlinkat, (long)target, dirfd,
			(long)name, 0, 0, 0);
}

static int xexists(int dirfd, const char *name)
{
	struct stat st;
	return TAWC_RAW(TAWC_SYS_fstatat, dirfd, (long)name, (long)&st,
			AT_SYMLINK_NOFOLLOW, 0, 0) == 0;
}

/* Inode numbers need the full u64 range; io.h's helpers are signed. */
static void u64_to_dec(unsigned long v, char *out /* >= 21 bytes */)
{
	char tmp[21];
	int i = 0;
	do { tmp[i++] = (char)('0' + v % 10); v /= 10; } while (v);
	int j = 0;
	while (i) out[j++] = tmp[--i];
	out[j] = 0;
}

/* "<tok><suffix>" into out (e.g. work-entry names, ".cnt" sidecars). */
static long tok_name(char *out, size_t cap, const char *tok,
		     const char *suffix)
{
	size_t pos = 0;
	long e = tawc_str_append(out, cap, &pos, tok);
	if (!e) e = tawc_str_append(out, cap, &pos, suffix);
	return e;
}

/* "tawcroot:link:<tok>" into out. */
static long tok_target(char *out, size_t cap, const char *tok)
{
	size_t pos = 0;
	long e = tawc_str_append(out, cap, &pos, TAWCROOT_LINK_TOKEN_PREFIX);
	if (!e) e = tawc_str_append(out, cap, &pos, tok);
	return e;
}

/* Token charset/length: an inode decimal, optional "-<k>" suffix. */
static int tok_valid(const char *tok)
{
	size_t n = 0;
	for (; tok[n]; n++)
		if (!((tok[n] >= '0' && tok[n] <= '9') || tok[n] == '-'))
			return 0;
	return n > 0 && n < TAWCROOT_LINK_TOKEN_MAX;
}

int tawcroot_link_target_is_token(const char *target, const char **tok_out)
{
	if (!target || memcmp(target, TAWCROOT_LINK_TOKEN_PREFIX,
			      TAWCROOT_LINK_TOKEN_PREFIX_LEN) != 0)
		return 0;
	const char *tok = target + TAWCROOT_LINK_TOKEN_PREFIX_LEN;
	if (!tok_valid(tok)) return 0;
	if (tok_out) *tok_out = tok;
	return 1;
}

long tawcroot_link_leaf_token(int dirfd, const char *suffix,
			      char *tok, size_t tok_cap)
{
	/* Token targets fit in 46 bytes: a full 64-byte read is not one. */
	char t[64];
	long n = TAWC_RAW(TAWC_SYS_readlinkat, dirfd, (long)suffix,
			  (long)t, (long)sizeof t, 0, 0);
	if (n == TAWC_EINVAL || n == TAWC_ENOENT || n == TAWC_ENOTDIR)
		return 0;
	if (n < 0) return n;
	if ((size_t)n >= sizeof t) return 0;
	t[n] = 0;
	const char *p;
	if (!tawcroot_link_target_is_token(t, &p)) return 0;
	long ce = tawc_str_copy(tok, tok_cap, p);
	return ce < 0 ? ce : 1;
}

/* ------------------------------------------------------------------ */
/* Refcount sidecars                                                   */

#define CNT_UNKNOWN (~0UL)
/* Fixed-width record: 10 digits + '\n'. One pwrite at offset 0 —
 * atomic against SIGKILL and lock-free readers (intent-free CLOBBER
 * can die mid-update with nothing to repair it). */
#define CNT_BYTES 11

/* 0 with *out = the count, or CNT_UNKNOWN when the sidecar is absent or
 * garbled; -errno (and CNT_UNKNOWN) when it could not be read at all
 * (EMFILE, ENOMEM, EIO...). Callers that only ever decrement may treat
 * both as unknown (overcount); ADD must not. */
static long cnt_read(const char *tok, unsigned long *out)
{
	*out = CNT_UNKNOWN;
	char name[TAWCROOT_LINK_TOKEN_MAX + 8];
	if (tok_name(name, sizeof name, tok, ".cnt")) return 0;
	long fd = tawc_openat(tawcroot_store_link_fd, name,
			      O_RDONLY | O_CLOEXEC, 0);
	if (fd == TAWC_ENOENT) return 0;
	if (fd < 0) return fd;
	char buf[CNT_BYTES + 1];
	long n = tawc_read((int)fd, buf, CNT_BYTES);
	tawc_close((int)fd);
	if (n < 0) return n;
	if (n != CNT_BYTES || buf[CNT_BYTES - 1] != '\n') return 0;
	unsigned long v = 0;
	for (int i = 0; i < CNT_BYTES - 1; i++) {
		if (buf[i] < '0' || buf[i] > '9') return 0;
		v = v * 10 + (unsigned long)(buf[i] - '0');
	}
	if (v) *out = v;  /* count 0 with a live sidecar is torn state */
	return 0;
}

static long cnt_write(const char *tok, unsigned long v)
{
	if (v == CNT_UNKNOWN) return 0;  /* unmaintainable count: leave as-is */
	char name[TAWCROOT_LINK_TOKEN_MAX + 8];
	long e = tok_name(name, sizeof name, tok, ".cnt");
	if (e) return e;
	long fd = tawc_openat(tawcroot_store_link_fd, name,
			      O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) return fd;
	char buf[CNT_BYTES];
	for (int i = CNT_BYTES - 2; i >= 0; i--) {
		buf[i] = (char)('0' + v % 10);
		v /= 10;
	}
	buf[CNT_BYTES - 1] = '\n';
	long w = TAWC_RAW(TAWC_SYS_pwrite64, fd, (long)buf, CNT_BYTES,
			  0, 0, 0);
	tawc_close((int)fd);
	return w == CNT_BYTES ? 0 : (w < 0 ? w : TAWC_EIO);
}

static void cnt_unlink(const char *tok)
{
	char name[TAWCROOT_LINK_TOKEN_MAX + 8];
	if (!tok_name(name, sizeof name, tok, ".cnt"))
		(void)xunlinkat(tawcroot_store_link_fd, name);
}

/* One reference to `tok` is gone; `n` is the count before. At zero the
 * sidecar goes BEFORE the object: a crash in between leaves a
 * sidecar-less object (reports 2, never deleted), never a stale sidecar
 * a future NEW of a recycled inode could inherit. */
static void cnt_drop(const char *tok, unsigned long n)
{
	if (n == CNT_UNKNOWN) return;
	if (n > 1) {
		(void)cnt_write(tok, n - 1);
		return;
	}
	cnt_unlink(tok);
	(void)xunlinkat(tawcroot_store_link_fd, tok);
}

unsigned long tawcroot_link_count_for_stat(const char *tok)
{
	if (tawcroot_store_link_fd < 0) return 2;
	unsigned long v;
	(void)cnt_read(tok, &v);
	return v == CNT_UNKNOWN ? 2 : v;
}

/* "<store><sub><name>" with `sub` "/link/" or "/tmp/". Both name
 * families follow the token rules, which also reject readlink's
 * " (deleted)" suffix and deeper components. */
static int host_path_in_store(const char *path, const char *sub,
			      char *name, size_t name_cap)
{
	size_t n = tawcroot_store_host_path_len;
	size_t sn = strlen(sub);
	if (!path || n == 0 || strlen(path) <= n + sn ||
	    memcmp(path, tawcroot_store_host_path, n) != 0 ||
	    memcmp(path + n, sub, sn) != 0 || !tok_valid(path + n + sn))
		return 0;
	return tawc_str_copy(name, name_cap, path + n + sn) >= 0;
}

int tawcroot_link_host_path_token(const char *path, char *tok,
				  size_t tok_cap)
{
	return host_path_in_store(path, "/link/", tok, tok_cap);
}

int tawcroot_link_host_path_tmp(const char *path, char *name,
				size_t name_cap)
{
	return host_path_in_store(path, "/tmp/", name, name_cap);
}

/* ------------------------------------------------------------------ */
/* Version file                                                        */

static long version_read(void)
{
	long fd = tawc_openat(g_store_fd, "version",
			      O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) return fd;
	char buf[16];
	long n = tawc_read((int)fd, buf, sizeof buf - 1);
	tawc_close((int)fd);
	if (n <= 0) return TAWC_EINVAL;
	long v = 0;
	for (long i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; i++)
		v = v * 10 + (buf[i] - '0');
	return v > 0 ? v : TAWC_EINVAL;
}

/* version > supported → DEGRADED (detection on, mutations refuse).
 * Silent: callers may run in a handler, where logging to fd 2 would
 * splice into the guest's stderr. */
static int version_gate(long ver)
{
	if (ver <= STORE_VERSION_SUPPORTED) return 0;
	g_state = TAWCROOT_STORE_DEGRADED;
	return 1;
}

static long version_write_initial(void)
{
	long fd = tawc_openat(g_store_fd, "version.new",
			      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return fd;
	static const char v[] = "1\n";
	long w = tawc_write((int)fd, v, 2);
	tawc_close((int)fd);
	if (w != 2) return w < 0 ? w : TAWC_EIO;
	return xrename(g_store_fd, "version.new", g_store_fd, "version", 0);
}

/* ------------------------------------------------------------------ */
/* Intent slot                                                         */

enum { OP_NONE = 0, OP_ADD = 1, OP_DEL = 2, OP_NEW = 3 };

struct intent_hdr {
	uint32_t magic;      /* 'TWLI' */
	uint32_t op;
	uint64_t cnt;        /* count-before; CNT_UNKNOWN when unmaintained */
	uint32_t tok_len;    /* excl. NUL */
	uint32_t p1_len;
	uint32_t p2_len;
};
#define INTENT_MAGIC 0x494c5754u

/* Write the slot via intent.new + rename so it is never torn. Paths
 * are HOST-real (guest views depend on per-session bind tables and
 * chroot state that recovery cannot assume); the file is store-
 * internal and never guest-visible. */
static long intent_write(uint32_t op, const char *tok, unsigned long cnt,
			 const char *p1, const char *p2)
{
	struct intent_hdr h = {
		.magic   = INTENT_MAGIC,
		.op      = op,
		.cnt     = cnt,
		.tok_len = (uint32_t)strlen(tok),
		.p1_len  = (uint32_t)(p1 ? strlen(p1) : 0),
		.p2_len  = (uint32_t)(p2 ? strlen(p2) : 0),
	};
	long fd = tawc_openat(g_store_fd, "intent.new",
			      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return fd;
	/* Every write must land in full: a short intent renamed into the
	 * slot reads as garbled (OP_NONE), leaving the mutation's crash
	 * window unjournaled. Short → abort the mutation. */
	int ok = tawc_write((int)fd, &h, sizeof h) == (long)sizeof h &&
		 tawc_write((int)fd, tok, h.tok_len) == (long)h.tok_len &&
		 (!h.p1_len ||
		  tawc_write((int)fd, p1, h.p1_len) == (long)h.p1_len) &&
		 (!h.p2_len ||
		  tawc_write((int)fd, p2, h.p2_len) == (long)h.p2_len);
	tawc_close((int)fd);
	if (!ok) {
		(void)xunlinkat(g_store_fd, "intent.new");
		return TAWC_EIO;
	}
	return xrename(g_store_fd, "intent.new", g_store_fd, "intent", 0);
}

static void intent_clear(void)
{
	(void)xunlinkat(g_store_fd, "intent");
}

/* Parse the slot into caller buffers. Returns the op (OP_NONE when the
 * slot is empty/absent/garbled — a garbled slot is cleared: it can only
 * come from a pre-crash torn intent.new that never got renamed, or fs
 * corruption; either way there is nothing recoverable in it). */
static int intent_read(char *tok, size_t tok_cap, unsigned long *cnt,
		       char *p1, size_t p1_cap, char *p2, size_t p2_cap)
{
	long fd = tawc_openat(g_store_fd, "intent", O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) return OP_NONE;
	struct intent_hdr h;
	long n = tawc_read((int)fd, &h, sizeof h);
	int op = OP_NONE;
	if (n == sizeof h && h.magic == INTENT_MAGIC &&
	    h.op >= OP_ADD && h.op <= OP_NEW &&
	    h.tok_len > 0 && h.tok_len < tok_cap &&
	    h.p1_len < p1_cap && h.p2_len < p2_cap) {
		if (tawc_read((int)fd, tok, h.tok_len) == (long)h.tok_len &&
		    tawc_read((int)fd, p1, h.p1_len) == (long)h.p1_len &&
		    tawc_read((int)fd, p2, h.p2_len) == (long)h.p2_len) {
			tok[h.tok_len] = 0;
			p1[h.p1_len]   = 0;
			p2[h.p2_len]   = 0;
			*cnt = (unsigned long)h.cnt;
			/* A corrupt slot must not steer recovery into
			 * arbitrary link/ names. */
			if (tok_valid(tok)) op = (int)h.op;
		}
	}
	tawc_close((int)fd);
	return op;
}

/* ------------------------------------------------------------------ */
/* Recovery                                                            */

/* Is (dirfd, name) exactly this cluster's token symlink? The guard
 * every recovery and abort path applies before touching a guest-tree
 * or work/ entry: recorded paths can be re-occupied after a crash, and
 * parked entries can be a racing rename's victim. */
static int entry_matches_token(int dirfd, const char *name, const char *tok)
{
	char got[TAWCROOT_LINK_TOKEN_MAX];
	return name[0] &&
	       tawcroot_link_leaf_token(dirfd, name, got, sizeof got) == 1 &&
	       tawc_streq(got, tok);
}

/* Repair a pending intent. Runs under the store lock; recheck-then-act
 * with absolute values, idempotent — recovery itself can be killed and
 * re-run. Rolls to the safe side (overcount/leak) wherever a window is
 * ambiguous. */
static void recover_locked(void)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	char *p1 = scratch->buf[0];
	char *p2 = scratch->buf[1];
	unsigned long n = CNT_UNKNOWN;

	int op = intent_read(tok, sizeof tok, &n,
			     p1, TAWCROOT_PATH_SCRATCH_SIZE,
			     p2, TAWCROOT_PATH_SCRATCH_SIZE);
	if (op == OP_NONE) {
		intent_clear();
		return;
	}

	char wname[TAWCROOT_LINK_TOKEN_MAX + 8];

	switch (op) {
	case OP_ADD:
		/* Staged present → the publish never happened: roll back
		 * (count := n, drop staging). Staged absent → either the
		 * publish completed or the crash predates staging; count :=
		 * n+1 covers both (worst case a +1 leak). */
		if (tok_name(wname, sizeof wname, tok, ".add")) break;
		if (xexists(g_work_fd, wname)) {
			(void)cnt_write(tok, n);
			(void)xunlinkat(g_work_fd, wname);
		} else {
			/* The redo increment must land or the count goes
			 * BELOW live referrers. If it can't be written,
			 * drop the sidecar: a missing count reports 2 and
			 * its cluster is never deleted — leak-safe. */
			if (n != CNT_UNKNOWN && cnt_write(tok, n + 1) < 0)
				cnt_unlink(tok);
		}
		break;

	case OP_DEL:
		if (tok_name(wname, sizeof wname, tok, ".del")) break;
		if (xexists(g_work_fd, wname)) {
			if (entry_matches_token(g_work_fd, wname, tok)) {
				/* Roll forward: the name is gone from the
				 * guest tree; finish the decrement. */
				cnt_drop(tok, n);
			} else if (n != CNT_UNKNOWN) {
				/* Parked entry isn't a reference to this
				 * cluster (racing rename swapped the name
				 * before the park): no decrement. */
				(void)cnt_write(tok, n);
			}
			(void)xunlinkat(g_work_fd, wname);
		} else {
			/* Park never happened, or the op completed through
			 * the parked unlink. Object still present → restore
			 * the pre-op count (a crash after the parked unlink
			 * re-runs this too: +0/+1 overcount, leak-safe). */
			if (xexists(tawcroot_store_link_fd, tok) &&
			    n != CNT_UNKNOWN)
				(void)cnt_write(tok, n);
		}
		break;

	case OP_NEW: {
		char sname[TAWCROOT_LINK_TOKEN_MAX + 8];
		char dname[TAWCROOT_LINK_TOKEN_MAX + 8];
		if (tok_name(sname, sizeof sname, tok, ".src")) break;
		if (tok_name(dname, sizeof dname, tok, ".dst")) break;

		if (xexists(tawcroot_store_link_fd, tok)) {
			/* Object present → roll forward by consuming
			 * still-staged entries only. A publish atomically
			 * destroys its staged entry, so staged-absent is a
			 * store-internal witness the publish happened
			 * exactly once. NEVER recreate a name from a
			 * recorded path — that mints phantom referrers
			 * when lock-free guest renames moved the original.
			 * EEXIST / vanished-parent parks the entry (leak,
			 * safe). */
			if (xexists(g_work_fd, dname) && p2[0])
				(void)xrename(g_work_fd, dname,
					      AT_FDCWD, p2,
					      RENAME_NOREPLACE);
			if (xexists(g_work_fd, sname) && p1[0])
				(void)xrename(g_work_fd, sname,
					      AT_FDCWD, p1,
					      RENAME_NOREPLACE);
		} else {
			/* Object absent → the point of no return was never
			 * crossed: roll back. Delete staged entries; delete
			 * the published dst only if it verifies as the
			 * matching token symlink (moved → content-safe
			 * strand). */
			(void)xunlinkat(g_work_fd, dname);
			(void)xunlinkat(g_work_fd, sname);
			if (entry_matches_token(AT_FDCWD, p2, tok))
				(void)xunlinkat(AT_FDCWD, p2);
			cnt_unlink(tok);
		}
		break;
	}
	}
	intent_clear();
}

/* ------------------------------------------------------------------ */
/* Lock                                                                */

/* In-process mutex: fcntl record locks are per-process, so threads
 * would pass through each other's. Plain futex — SIGKILL takes the
 * whole process. Known bounded failures: a fork while a sibling thread
 * holds it wedges the child's first link op, and a guest signal handler
 * that links while interrupting a link op on the same thread
 * self-deadlocks. Readers only ever take it bounded (mu_lock_bounded). */
static int g_mu;

static void mu_lock(void)
{
	int expected = 0;
	if (__atomic_compare_exchange_n(&g_mu, &expected, 1, 0,
					__ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return;
	for (;;) {
		int prev = __atomic_exchange_n(&g_mu, 2, __ATOMIC_ACQUIRE);
		if (prev == 0) return;
		(void)TAWC_RAW(TAWC_SYS_futex, (long)&g_mu,
			       128 /*PRIVATE*/ | 0 /*WAIT*/, 2, 0, 0, 0);
	}
}

/* mu_lock for the lock-free readers' upgrade (getdents, token hits):
 * they must never wedge on a holder that can't release — a fork
 * child's inherited lock, or this thread's own op interrupted by a
 * guest signal handler. Gives up after ~20 ms; the caller treats the
 * store as absent for this call and the next one retries. */
static int mu_lock_bounded(void)
{
	int expected = 0;
	if (__atomic_compare_exchange_n(&g_mu, &expected, 1, 0,
					__ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return 1;
	for (int i = 0; i < 20; i++) {
		if (__atomic_exchange_n(&g_mu, 2, __ATOMIC_ACQUIRE) == 0)
			return 1;
		struct { long sec, nsec; } ts = { 0, 1000000 };
		(void)TAWC_RAW(TAWC_SYS_futex, (long)&g_mu,
			       128 /*PRIVATE*/ | 0 /*WAIT*/, 2, (long)&ts,
			       0, 0);
	}
	return 0;
}

static void mu_unlock(void)
{
	if (__atomic_exchange_n(&g_mu, 0, __ATOMIC_RELEASE) == 2)
		(void)TAWC_RAW(TAWC_SYS_futex, (long)&g_mu,
			       128 /*PRIVATE*/ | 1 /*WAKE*/, 1, 0, 0, 0);
}

static long file_lock(int fd, short type, int wait)
{
	struct tawc_flock fl = { .l_type = type };
	long rv;
	do {
		rv = TAWC_RAW(TAWC_SYS_fcntl, fd,
			      wait ? F_SETLKW : F_SETLK, (long)&fl, 0, 0, 0);
	} while (rv == TAWC_EINTR);
	return rv;
}

/* Under mu: open a LATENT store that another process (or a killed
 * child) has created since configure — or create it. The subdir
 * mkdirs are EEXIST-tolerant, which heals a half-created store. */
static void latent_open_locked(int create)
{
	if (g_state == TAWCROOT_STORE_LATENT &&
	    (create || xexists(AT_FDCWD, tawcroot_store_host_path)) &&
	    store_open() < 0)
		g_state = TAWCROOT_STORE_OFF;
}

/* Mutex, then the fcntl lock (lazily opened, reserved, O_CLOEXEC: an
 * exec releases it, which recovery treats as a crashed holder). Then
 * re-check the version (a newer APK may have migrated the store under
 * a long-lived guest) and repair any leftover intent. 0, or -errno
 * with everything released. */
static long store_lock(void)
{
	mu_lock();
	latent_open_locked(0);
	if (g_state != TAWCROOT_STORE_READY) {
		mu_unlock();
		return TAWC_EPERM;
	}
	if (g_lock_fd < 0) {
		long fd = tawc_openat(g_store_fd, "lock",
				      O_RDWR | O_CREAT | O_CLOEXEC, 0600);
		if (fd < 0) { mu_unlock(); return fd; }
		long resv = tawcroot_fd_reserve((int)fd);
		if (resv < 0) {
			tawc_close((int)fd);
			mu_unlock();
			return resv;
		}
		g_lock_fd = (int)resv;
	}
	long rv = file_lock(g_lock_fd, F_WRLCK, 1);
	if (rv < 0) { mu_unlock(); return rv; }

	long ver = version_read();
	if (ver > 0 && version_gate(ver)) {
		(void)file_lock(g_lock_fd, F_UNLCK, 0);
		mu_unlock();
		return TAWC_EPERM;
	}

	recover_locked();
	return 0;
}

static void store_unlock(void)
{
	(void)file_lock(g_lock_fd, F_UNLCK, 0);
	mu_unlock();
}

/* ------------------------------------------------------------------ */
/* Store open / create                                                 */

static long open_subdir(int parent, const char *name)
{
	long mk = TAWC_RAW(TAWC_SYS_mkdirat, parent, (long)name, 0700,
			   0, 0, 0);
	if (mk < 0 && mk != TAWC_EEXIST) return mk;
	return tawc_openat(parent, name, O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
}

/* Open the store at tawcroot_store_host_path, creating what is missing
 * (EEXIST-tolerant, so the next opener heals a killed creator; tmp/
 * postdates v1 stores and is healed the same way), and reserve the
 * fds. 0 / -errno; on failure every unreserved fd is closed (reserved
 * ones stay, idle). */
static long store_open(void)
{
	static const char *const sub[] = { 0, "link", "work", "tmp" };
	long fd[4], rv = 0;
	int n = 0, nres = 0;
	for (; n < 4; n++) {
		rv = n ? open_subdir((int)fd[0], sub[n])
		       : open_subdir(AT_FDCWD, tawcroot_store_host_path);
		if (rv < 0) break;
		fd[n] = rv;
	}
	for (; rv >= 0 && nres < 4; nres++) {
		rv = tawcroot_fd_reserve((int)fd[nres]);
		if (rv < 0) break;
		fd[nres] = rv;
	}
	if (rv < 0) {
		for (int i = nres; i < n; i++) tawc_close((int)fd[i]);
		return rv;
	}
	g_store_fd = (int)fd[0];
	tawcroot_store_link_fd = (int)fd[1];
	g_work_fd = (int)fd[2];
	g_tmp_fd = (int)fd[3];

	/* Objects live on this fs only: the fd-nlink fixup's early-out. */
	struct stat sst;
	if (TAWC_RAW(TAWC_SYS_fstat, g_store_fd, (long)&sst, 0, 0, 0, 0) == 0)
		tawcroot_store_dev = (unsigned long)sst.st_dev;

	long ver = version_read();
	if (ver == TAWC_ENOENT || ver == TAWC_EINVAL) {
		/* Fresh or half-created store: stamp v1. */
		long vw = version_write_initial();
		if (vw < 0) ver = vw; else ver = STORE_VERSION_SUPPORTED;
	}
	if (ver < 0) {
		g_state = TAWCROOT_STORE_OFF;
		return ver;
	}
	if (version_gate(ver)) return 0;
	g_state = TAWCROOT_STORE_READY;
	return 0;
}

/* LATENT → READY (creating the store) on the first mutation. */
static long store_ensure(void)
{
	if (g_state == TAWCROOT_STORE_LATENT) {
		mu_lock();
		latent_open_locked(1);
		mu_unlock();
	}
	return g_state == TAWCROOT_STORE_READY ? 0 : TAWC_EPERM;
}

long tawcroot_linkstore_tmp_dirfd(void)
{
	long rv = store_ensure();
	if (rv < 0) return rv;
	return g_tmp_fd >= 0 ? g_tmp_fd : TAWC_ENOENT;
}

int tawcroot_linkstore_state(void)
{
	return g_state;
}

int tawcroot_linkstore_latent_upgrade(void)
{
	if (tawcroot_store_link_fd >= 0) return tawcroot_store_link_fd;
	/* Lock-free probe first: listings with symlinks call this. */
	if (g_state != TAWCROOT_STORE_LATENT ||
	    !xexists(AT_FDCWD, tawcroot_store_host_path) ||
	    !mu_lock_bounded())
		return -1;
	latent_open_locked(0);
	mu_unlock();
	return tawcroot_store_link_fd;
}

/* Canonicalise the configured path once, before any handler reads it
 * lock-free: -r may spell it through symlinks (/data/user/0 →
 * /data/data) and every compare against a /proc fd link (linkat
 * backstops, fd-nlink fixup, tmpfile publish) needs the kernel's
 * spelling. A not-yet-created store canonicalises its deepest existing
 * ancestor; the missing tail holds no symlinks. */
static void canonicalise_store_path(void)
{
	char *path = tawcroot_store_host_path;
	size_t len = tawcroot_store_host_path_len;
	size_t cut = len;
	long fd;
	for (;;) {
		char saved = path[cut];
		path[cut] = 0;
		fd = tawc_openat(AT_FDCWD, path, O_PATH | O_CLOEXEC, 0);
		path[cut] = saved;
		if (fd >= 0) break;
		while (cut > 0 && path[cut - 1] != '/') cut--;
		while (cut > 1 && path[cut - 1] == '/') cut--;
		if (cut <= 1) return;
	}
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *buf = scratch->buf[0];
	long n = tawcroot_proc_fd_to_host_path((int)fd, buf,
					       TAWCROOT_PATH_SCRATCH_SIZE);
	tawc_close((int)fd);
	if (n <= 0) return;
	/* The tail, slash runs collapsed as the kernel would spell it. */
	size_t pos = (size_t)n;
	for (size_t i = cut; i < len; i++) {
		if (path[i] == '/' && (buf[pos - 1] == '/' || i + 1 == len))
			continue;
		if (pos + 1 >= TAWCROOT_PATH_SCRATCH_SIZE) return;
		buf[pos++] = path[i];
	}
	buf[pos] = 0;
	if (tawc_str_copy(path, sizeof tawcroot_store_host_path, buf) > 0)
		tawcroot_store_host_path_len = pos;
}

void tawcroot_linkstore_configure(const char *store_host_path)
{
	g_state = TAWCROOT_STORE_OFF;
	g_store_fd = -1;
	tawcroot_store_link_fd = -1;
	g_work_fd = -1;
	g_tmp_fd = -1;
	g_lock_fd = -1;
	tawcroot_store_host_path[0] = 0;
	tawcroot_store_host_path_len = 0;
	tawcroot_store_dev = 0;

	if (!store_host_path || store_host_path[0] != '/') return;
	long n = tawc_str_copy(tawcroot_store_host_path,
			       sizeof tawcroot_store_host_path,
			       store_host_path);
	if (n <= 0) return;
	tawcroot_store_host_path_len = (size_t)n;
	canonicalise_store_path();

	if (!xexists(AT_FDCWD, tawcroot_store_host_path)) {
		g_state = TAWCROOT_STORE_LATENT;
		return;
	}
	if (store_open() < 0) {
		g_state = TAWCROOT_STORE_OFF;
		return;
	}
	/* The one place the version gate may log: never in a handler. */
	if (g_state == TAWCROOT_STORE_DEGRADED) {
		tawc_io_str("tawcroot: linkstore version is newer than "
			    "supported; mutations disabled\n");
	}
	/* Lock and repair only when a previous holder died mid-op. */
	if (g_state == TAWCROOT_STORE_READY &&
	    xexists(g_store_fd, "intent"))
		(void)tawcroot_linkstore_recover_now();
}

long tawcroot_linkstore_recover_now(void)
{
	long rv = store_lock();  /* recovery runs inside */
	if (rv == 0) store_unlock();
	return rv;
}

/* ------------------------------------------------------------------ */
/* Mutations                                                           */

/* Host-real path of (dirfd, suffix), "" when it can't be composed —
 * that only turns the matching recovery branch into a no-op (leak). */
static void compose_host_path(int dirfd, const char *suffix,
			      char *out, size_t cap)
{
	long n = tawcroot_proc_fd_to_host_path(dirfd, out, cap);
	size_t pos = (size_t)n;
	if (n <= 0 ||
	    (suffix[0] && (tawc_str_append(out, cap, &pos, "/") ||
			   tawc_str_append(out, cap, &pos, suffix))))
		out[0] = 0;
}

/* Journal `op` with the host paths of (fd1, s1) and, for NEW, (fd2, s2). */
static long intent_begin(uint32_t op, const char *tok, unsigned long cnt,
			 int fd1, const char *s1, int fd2, const char *s2)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *p1 = scratch->buf[0];
	char *p2 = scratch->buf[1];
	compose_host_path(fd1, s1, p1, TAWCROOT_PATH_SCRATCH_SIZE);
	p2[0] = 0;
	if (s2) compose_host_path(fd2, s2, p2, TAWCROOT_PATH_SCRATCH_SIZE);
	return intent_write(op, tok, cnt, p1, p2);
}

long tawcroot_link_add(const char *tok, int dfd, const char *dsuf)
{
	if (store_lock() < 0) return TAWC_EPERM;
	char wname[TAWCROOT_LINK_TOKEN_MAX + 8];
	char target[64];
	unsigned long n;
	long rv = TAWC_ENOENT;
	/* A dangling emulated name (object lost): "not linked yet". */
	if (!xexists(tawcroot_store_link_fd, tok)) goto unlock;
	rv = TAWC_ENAMETOOLONG;
	if (tok_name(wname, sizeof wname, tok, ".add") ||
	    tok_target(target, sizeof target, tok))
		goto unlock;
	/* An unreadable (not just absent) sidecar fails the link: the
	 * increment would be skipped and the name published uncounted. */
	rv = cnt_read(tok, &n);
	if (rv < 0) goto unlock;
	rv = intent_begin(OP_ADD, tok, n, dfd, dsuf, -1, 0);
	if (rv < 0) goto unlock;

	/* Tokens are recycled inodes: drop a previous era's strand so
	 * recovery's "staged present?" never reads it as its own. */
	(void)xunlinkat(g_work_fd, wname);
	rv = xsymlink(target, g_work_fd, wname);
	if (rv < 0) goto clear;

	/* The increment must land before the name appears; an unknown
	 * count stays unknown (reports 2, never deleted). */
	rv = cnt_write(tok, n == CNT_UNKNOWN ? CNT_UNKNOWN : n + 1);
	if (rv == 0) {
		/* EEXIST is link(2)'s; ENOENT = dst parent vanished. */
		rv = xrename(g_work_fd, wname, dfd, dsuf, RENAME_NOREPLACE);
		if (rv < 0) (void)cnt_write(tok, n);
	}
	if (rv < 0) (void)xunlinkat(g_work_fd, wname);
clear:
	intent_clear();
unlock:
	store_unlock();
	return rv;
}

long tawcroot_link_del(const char *tok, int dfd, const char *dsuf)
{
	/* No usable store: plain unlink, the object leaks (safe). */
	if (store_lock() < 0)
		return TAWC_RAW(TAWC_SYS_unlinkat, dfd, (long)dsuf,
				0, 0, 0, 0);
	char wname[TAWCROOT_LINK_TOKEN_MAX + 8];
	unsigned long n;
	long rv = TAWC_ENAMETOOLONG;
	if (tok_name(wname, sizeof wname, tok, ".del")) goto unlock;
	(void)cnt_read(tok, &n);  /* unreadable → unknown: overcount */
	rv = intent_begin(OP_DEL, tok, n, dfd, dsuf, -1, 0);
	if (rv < 0) goto unlock;

	(void)xunlinkat(g_work_fd, wname);  /* prior-era residue */
	/* Park: atomic disappearance of the guest name. ENOENT = lost
	 * the race to another unlink. */
	rv = xrename(dfd, dsuf, g_work_fd, wname, 0);
	if (rv < 0) goto clear;

	/* The park moved whatever was at the name at rename time, which a
	 * lock-free rename may have swapped since the handler's probe. A
	 * swapped-in file still satisfies the unlink but contributed no
	 * count; a swapped-in directory goes back (EISDIR, like the
	 * kernel — if a create took the name meanwhile it stays parked,
	 * content-safe). */
	if (entry_matches_token(g_work_fd, wname, tok)) {
		cnt_drop(tok, n);
	} else {
		struct stat pst;
		if (TAWC_RAW(TAWC_SYS_fstatat, g_work_fd, (long)wname,
			     (long)&pst, AT_SYMLINK_NOFOLLOW, 0, 0) == 0 &&
		    S_ISDIR(pst.st_mode)) {
			(void)xrename(g_work_fd, wname, dfd, dsuf,
				      RENAME_NOREPLACE);
			rv = TAWC_EISDIR;
			goto clear;
		}
	}
	(void)xunlinkat(g_work_fd, wname);
clear:
	intent_clear();
unlock:
	store_unlock();
	return rv;
}

long tawcroot_link_new(int sfd, const char *ssuf, int dfd, const char *dsuf)
{
	if (store_ensure() < 0 || store_lock() < 0) return TAWC_EPERM;

	/* Token = source inode (the rename preserves it), suffixed when a
	 * host-level copy left a stale object at that number. */
	char base[24];
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	char sname[TAWCROOT_LINK_TOKEN_MAX + 8];
	char dname[TAWCROOT_LINK_TOKEN_MAX + 8];
	char target[64];
	struct stat st;
	long rv = TAWC_RAW(TAWC_SYS_fstatat, sfd, (long)ssuf, (long)&st,
			   AT_SYMLINK_NOFOLLOW, 0, 0);
	if (rv < 0) goto unlock;
	u64_to_dec((unsigned long)st.st_ino, base);
	(void)tawc_str_copy(tok, sizeof tok, base);
	rv = TAWC_EIO;
	for (long k = 1; xexists(tawcroot_store_link_fd, tok); k++) {
		size_t pos = 0;
		if (k > 999 ||
		    tawc_str_append(tok, sizeof tok, &pos, base) ||
		    tawc_str_append(tok, sizeof tok, &pos, "-") ||
		    tawc_str_append_dec(tok, sizeof tok, &pos, k))
			goto unlock;
	}
	rv = TAWC_ENAMETOOLONG;
	if (tok_name(sname, sizeof sname, tok, ".src") ||
	    tok_name(dname, sizeof dname, tok, ".dst") ||
	    tok_target(target, sizeof target, tok))
		goto unlock;
	rv = intent_begin(OP_NEW, tok, CNT_UNKNOWN, sfd, ssuf, dfd, dsuf);
	if (rv < 0) goto unlock;

	/* Stage BOTH names before the object rename: recovery's roll-
	 * forward reads "staged absent" as "published", which is only
	 * sound for src if the object's presence implies src was staged. */
	(void)xunlinkat(g_work_fd, dname);
	(void)xunlinkat(g_work_fd, sname);
	rv = xsymlink(target, g_work_fd, dname);
	if (rv == 0) rv = xsymlink(target, g_work_fd, sname);
	/* Publish dst (atomic appearance; link()'s EEXIST for free). */
	if (rv == 0)
		rv = xrename(g_work_fd, dname, dfd, dsuf, RENAME_NOREPLACE);
	if (rv < 0) {
		(void)xunlinkat(g_work_fd, dname);
		(void)xunlinkat(g_work_fd, sname);
		goto clear;
	}

	/* Overwrite any stale sidecar (host copies bake them against
	 * renumbered inodes); a stale 1 left behind would delete the
	 * object on the first unlink. Then the point of no return. */
	rv = cnt_write(tok, 2);
	if (rv == 0)
		rv = xrename(sfd, ssuf, tawcroot_store_link_fd, tok,
			     RENAME_NOREPLACE);
	if (rv < 0) {
		/* Abort under the lock; dst was briefly visible. EXDEV =
		 * cross-fs bind source, the caller falls back to v1. */
		(void)xunlinkat(g_work_fd, sname);
		if (entry_matches_token(dfd, dsuf, tok))
			(void)xunlinkat(dfd, dsuf);
		cnt_unlink(tok);
		goto clear;
	}

	/* Publish src into the one-syscall vacancy. EEXIST (a create raced
	 * it) or ENOENT (parent gone) leave it parked: a safe leak. */
	(void)xrename(g_work_fd, sname, sfd, ssuf, RENAME_NOREPLACE);
clear:
	intent_clear();
unlock:
	store_unlock();
	return rv;
}

long tawcroot_link_clobber(int ofd, const char *osuf,
			   int nfd, const char *nsuf,
			   unsigned int rflags)
{
	/* No usable store: plain rename, the count goes stale high. */
	if (store_lock() < 0) return xrename(ofd, osuf, nfd, nsuf, rflags);
	/* Re-probe under the lock; the handler's probe was lock-free. */
	char cur[TAWCROOT_LINK_TOKEN_MAX];
	unsigned long n = CNT_UNKNOWN;
	int hit = tawcroot_link_leaf_token(nfd, nsuf, cur, sizeof cur) == 1;
	if (hit) (void)cnt_read(cur, &n);
	long rv = xrename(ofd, osuf, nfd, nsuf, rflags);
	/* Decrement after the name is gone. No intent: every crash window
	 * is a +1 overcount or a sidecar-less orphan, both leak-safe. */
	if (rv == 0 && hit) cnt_drop(cur, n);
	store_unlock();
	return rv;
}

/* ------------------------------------------------------------------ */
/* Linkable O_TMPFILE objects (tmp/)                                   */

long tawcroot_link_tmpfile_open(int dfd, const char *dsuf, int flags,
				int mode)
{
	/* Kernel shape first: O_TMPFILE requires write access. */
	if ((flags & O_ACCMODE) == O_RDONLY) return TAWC_EINVAL;

	/* The guest's operand must be an (existing) directory — the file
	 * itself lives in the store, so reproduce the kernel's errno by
	 * probing. */
	struct stat dst;
	long rv = TAWC_RAW(TAWC_SYS_fstatat, dfd, (long)dsuf, (long)&dst,
			   0, 0, 0);
	if (rv < 0) return rv;
	if (!S_ISDIR(dst.st_mode)) return TAWC_ENOTDIR;

	if (store_ensure() < 0 || g_tmp_fd < 0) return TAWC_EAGAIN;

	/* Create under a letter-prefixed unique name (never confusable
	 * with published names), then rename to the inode decimal. No
	 * lock: the unique name is ours by pid+counter, and a live file
	 * holding our fresh inode number cannot exist — a stale occupant
	 * (renumbering host copy) is uncounted scratch the rename clears. */
	static int g_tmp_seq;
	long pid = TAWC_RAW(TAWC_SYS_getpid, 0, 0, 0, 0, 0, 0);
	int  seq = __atomic_add_fetch(&g_tmp_seq, 1, __ATOMIC_RELAXED);
	char uname[48];
	size_t pos = 0;
	if (tawc_str_append(uname, sizeof uname, &pos, "n") ||
	    tawc_str_append_dec(uname, sizeof uname, &pos, pid) ||
	    tawc_str_append(uname, sizeof uname, &pos, "-") ||
	    tawc_str_append_dec(uname, sizeof uname, &pos, seq))
		return TAWC_EAGAIN;

	long fd = tawc_openat(g_tmp_fd, uname,
			      (flags | O_CREAT | O_EXCL), mode);
	if (fd < 0) return fd;

	struct stat st;
	rv = TAWC_RAW(TAWC_SYS_fstat, fd, (long)&st, 0, 0, 0, 0);
	char iname[24];
	if (rv == 0) {
		u64_to_dec((unsigned long)st.st_ino, iname);
		rv = xrename(g_tmp_fd, uname, g_tmp_fd, iname, 0);
	}
	if (rv < 0) {
		(void)xunlinkat(g_tmp_fd, uname);
		tawc_close((int)fd);
		return rv;
	}
	return fd;
}

long tawcroot_link_publish_tmp(const char *name, int dfd, const char *dsuf)
{
	if (g_state != TAWCROOT_STORE_READY || g_tmp_fd < 0)
		return TAWC_EXDEV;
	return xrename(g_tmp_fd, name, dfd, dsuf, RENAME_NOREPLACE);
}

void tawcroot_linkstore_tmp_sweep(void)
{
	if (g_state != TAWCROOT_STORE_READY || g_tmp_fd < 0) return;
	long dfd = tawc_openat(g_tmp_fd, ".",
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (dfd < 0) return;
	long now[2];
	if (TAWC_RAW(TAWC_SYS_clock_gettime, 0 /*CLOCK_REALTIME*/,
		     (long)now, 0, 0, 0, 0) != 0) {
		tawc_close((int)dfd);
		return;
	}
	long cutoff = now[0] - 7L * 24 * 3600;

	/* No lock: unlink is atomic and the only raceable loser is a
	 * 7-day-old temp whose owner publishes right now — its rename
	 * ENOENTs, the same degradation the age gate already accepts. */
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *buf = scratch->buf[0];
	for (;;) {
		long n = TAWC_RAW(TAWC_SYS_getdents64, dfd, (long)buf,
				  TAWCROOT_PATH_SCRATCH_SIZE, 0, 0, 0);
		if (n <= 0) break;
		long off = 0;
		/* linux_dirent64: d_reclen u16 at +16, d_name at +19. */
		while (off + 19 < n) {
			unsigned short reclen;
			memcpy(&reclen, buf + off + 16, sizeof reclen);
			if (reclen < 20 || off + reclen > n) break;
			const char *nm = buf + off + 19;
			off += reclen;
			if (nm[0] == '.') continue;
			struct stat st;
			if (TAWC_RAW(TAWC_SYS_fstatat, dfd, (long)nm,
				     (long)&st, AT_SYMLINK_NOFOLLOW,
				     0, 0) != 0)
				continue;
			if (S_ISREG(st.st_mode) && st.st_mtime < cutoff)
				(void)xunlinkat((int)dfd, nm);
		}
	}
	tawc_close((int)dfd);
}
