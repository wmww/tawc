/* `/dev/shm` emulation. See include/shm.h.
 *
 * The names are the IPC broker's (ipc.h, notes/tawcroot/ipc-broker.md):
 * every process of the rootfs shares them, as POSIX requires. A
 * segment is a broker-held memfd, handed out by SCM_RIGHTS; this file
 * turns that fd into the guest's (its own description and access mode
 * where the kernel allows a reopen), and handles the read-only reopen
 * Android forbids for memfds by migrating the segment to a file. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "ipc.h"
#include "linkstore.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "shm.h"
#include "syscalls_fs.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

#ifndef O_ACCMODE
# define O_ACCMODE 00000003
#endif

static size_t name_len(const char *name)
{
	size_t n = 0;
	while (name[n]) n++;
	return n;
}

/* A broker request about `name`. A name another process is migrating
 * is busy while it swaps fds (a handler's critical section of a few
 * syscalls; the copy happens before): wait it out here, a little. No
 * broker at all is a system without /dev/shm: ENOENT. */
static long broker(uint32_t op, int64_t a0, int64_t a1, const char *data,
		   size_t len, int *fd, int64_t v[2])
{
	const int64_t a[6] = { a0, a1, 0, (int64_t)len, 0, 0 };
	for (int tries = 0; ; tries++) {
		struct ipc_rep rep;
		int64_t out[2] = { 0, 0 };
		long rv = tawcroot_ipc_call(op, a, data, len, out, sizeof out,
					    &rep, fd);
		if (rv == TAWC_ENOSYS || rv == TAWC_EIDRM) return TAWC_ENOENT;
		if (rv != IPC_BUSY) {
			if (v) { v[0] = out[0]; v[1] = out[1]; }
			return rv;
		}
		/* Stopped mid-swap: report it as an interrupted call. */
		if (tries >= 2000) return TAWC_EINTR;
		struct { long s, ns; } ts = { 0, 1000000 };
		(void)TAWC_RAW(TAWC_SYS_nanosleep, (long)&ts, 0, 0, 0, 0, 0);
	}
}

/* Serializes this process's migrations (from begin to end). Opens of
 * other threads need no lock: an fd they got before the hold is ours
 * and gets swapped too; one they ask for during it waits on the broker. */
static int g_mu;

static void mu_lock(void)
{
	while (__atomic_exchange_n(&g_mu, 1, __ATOMIC_ACQUIRE))
		(void)TAWC_RAW(TAWC_SYS_futex, (long)&g_mu, 128, 1, 0, 0, 0);
}

static void mu_unlock(void)
{
	__atomic_store_n(&g_mu, 0, __ATOMIC_RELEASE);
	(void)TAWC_RAW(TAWC_SYS_futex, (long)&g_mu, 128 | 1, 1, 0, 0, 0);
}

void tawcroot_shm_after_fork(void)
{
	if (g_mu) g_mu = 0;
}

/* A reopen of `fd` via /proc/self/fd: the guest's own description and
 * access mode, as a real /dev/shm open gives. Android SELinux denies it
 * for memfds; see migrate_ro. */
static long proc_reopen(int fd, int flags)
{
	char path[32];
	long n = tawc_proc_fd_path(path, sizeof path, fd, 0);
	if (n < 0) return n;
	int oflags = (flags & O_ACCMODE);
	if (flags & O_CLOEXEC) oflags |= O_CLOEXEC;
	return tawc_openat(AT_FDCWD, path, oflags, 0);
}

static long migrate_prepare(int src, char *buf);
static long migrate_commit(int tf, const int *fds, size_t n,
			   const struct stat *seg);
static long fds_with_inode(unsigned long dev, unsigned long ino, int *out,
			   size_t cap, char *buf);

/* Did the segment change since `a` (a write, a truncate)? shmem
 * updates mtime/ctime on writes through fds; a mapping created since
 * the copy is not seen, as before. */
static int changed(const struct stat *a, const struct stat *b)
{
	return a->st_size != b->st_size ||
	       a->st_mtim.tv_sec != b->st_mtim.tv_sec ||
	       a->st_mtim.tv_nsec != b->st_mtim.tv_nsec ||
	       a->st_ctim.tv_sec != b->st_ctim.tv_sec ||
	       a->st_ctim.tv_nsec != b->st_ctim.tv_nsec;
}

/* A narrower-mode open of a memfd segment: copy it to a file (which
 * /proc/self/fd can reopen), then, if the broker agrees no other
 * process ever received it and the segment didn't change during the
 * copy, swap the file in for every fd of ours naming it (collected
 * under the hold) and for the broker's. `fd` is ours from the broker.
 * 0 or -errno (nothing changed). A CLONE_VM child (one connection per
 * call) doesn't migrate. */
__attribute__((noinline))
static long migrate_ro(const char *name, int fd)
{
	if (tawcroot_ipc_foreign()) return TAWC_EBUSY;
	struct stat st0, st1;
	long r = TAWC_RAW(TAWC_SYS_fstat, fd, (long)&st0, 0, 0, 0, 0);
	if (r < 0) return r;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	long tf = migrate_prepare(fd, scratch->buf[0]);
	if (tf < 0) return tf;
	size_t nl = name_len(name);
	const int64_t begin[6] = { 1, (int64_t)st0.st_dev,
				   (int64_t)st0.st_ino, (int64_t)nl, 0, 0 };
	struct ipc_rep rep;
	/* One migration of ours at a time: a second thread's would see
	 * the first's hold as someone else's. */
	mu_lock();
	long tok = tawcroot_ipc_call(IPC_OP_PSHM_MIGRATE, begin, name, nl, 0,
				     0, &rep, 0);
	if (tok <= 0) {
		mu_unlock();
		tawc_close((int)tf);
		return tok < 0 ? tok : TAWC_EBUSY;
	}
	int fds[64];
	r = TAWC_RAW(TAWC_SYS_fstat, fd, (long)&st1, 0, 0, 0, 0);
	if (r == 0 && changed(&st0, &st1)) r = TAWC_EBUSY;
	long n = r < 0 ? r : fds_with_inode(st0.st_dev, st0.st_ino, fds, 64,
					    scratch->buf[0]);
	r = n < 0 ? n : migrate_commit((int)tf, fds, (size_t)n, &st0);
	const int64_t end[6] = { 0, tok, 0, 0, 0, 0 };
	(void)tawcroot_ipc_call_fd(IPC_OP_PSHM_MIGRATE, end, 0, 0,
				   r == 0 ? fd : -1, &rep);
	mu_unlock();
	if (n < 0) tawc_close((int)tf);
	return r;
}

/* The process's umask, from /proc/self/status ("Umask:\t0022"; a probe
 * by umask(2) would briefly clear it for every thread). 0 if unknown. */
__attribute__((noinline))
static int current_umask(void)
{
	long fd = tawc_openat(AT_FDCWD, "/proc/self/status",
			      O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) return 0;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *buf = scratch->buf[0];
	long n = tawc_read((int)fd, buf, TAWCROOT_PATH_SCRATCH_SIZE - 1);
	tawc_close((int)fd);
	if (n <= 0) return 0;
	buf[n] = 0;
	static const char key[] = "\nUmask:";
	for (long i = 0; i + (long)sizeof key < n; i++) {
		if (memcmp(buf + i, key, sizeof key - 1) != 0) continue;
		int m = 0;
		for (long j = i + (long)sizeof key - 1; j < n; j++) {
			if (buf[j] == ' ' || buf[j] == '\t') continue;
			if (buf[j] < '0' || buf[j] > '7') break;
			m = m * 8 + (buf[j] - '0');
		}
		return m & 0777;
	}
	return 0;
}

long tawcroot_shm_open(const char *name, int flags, int mode)
{
	if (!name || name[0] == 0) return TAWC_EINVAL;
	size_t nl = name_len(name);
	if (nl > TAWCROOT_SHM_NAME_MAX) return TAWC_ENAMETOOLONG;

	/* The creation mode is masked like any file's. */
	if (flags & O_CREAT) mode &= ~current_umask();

	int fd = -1;
	long r = broker(IPC_OP_PSHM_OPEN, flags, mode, name, nl, &fd, 0);
	if (r < 0 || fd < 0) return r < 0 ? r : TAWC_EIO;
	long g = proc_reopen(fd, flags);
	if (g < 0 && (flags & O_ACCMODE) != O_RDWR) {
		/* Another thread of ours may have migrated it meanwhile,
		 * swapping our fd too: retry the reopen either way. */
		(void)migrate_ro(name, fd);
		g = proc_reopen(fd, flags);
	}
	if (g >= 0) {
		tawc_close(fd);
	} else {
		/* Degraded but working: the broker's description (shared
		 * offset and flags, O_RDWR), for a memfd segment another
		 * process holds or that is mapped here. */
		g = fd;
		if (!(flags & O_CLOEXEC)) (void)tawc_fcntl(fd, F_SETFD, 0);
	}
	if (flags & O_TRUNC) {
		long tr = TAWC_RAW(TAWC_SYS_ftruncate, g, 0, 0, 0, 0, 0);
		if (tr < 0) {
			tawc_close((int)g);
			return tr;
		}
	}
	return g;
}

long tawcroot_shm_unlink(const char *name)
{
	if (!name || name[0] == 0) return TAWC_EINVAL;
	return broker(IPC_OP_PSHM_UNLINK, 0, 0, name, name_len(name), 0, 0);
}

long tawcroot_shm_link(const char *old, const char *nw, int rename,
		       int rflags)
{
	size_t ol = name_len(old), nl = name_len(nw);
	if (ol > TAWCROOT_SHM_NAME_MAX || nl > TAWCROOT_SHM_NAME_MAX)
		return TAWC_ENAMETOOLONG;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *buf = scratch->buf[3];
	for (size_t i = 0; i < ol; i++) buf[i] = old[i];
	for (size_t i = 0; i < nl; i++) buf[ol + i] = nw[i];
	return broker(rename ? IPC_OP_PSHM_RENAME : IPC_OP_PSHM_LINK,
		      (int64_t)ol, rflags, buf, ol + nl, 0, 0);
}

/* ---------- migration to file backing ---------- */

/* A migrated segment is an unnamed O_TMPFILE with mode
 * SHM_FILE_TAG | seals: sticky + nlink 0 marks it (recognisable from
 * the fd alone, in any process it reaches), and the group/other bits
 * hold its F_SEAL_* set (SEAL..EXEC, 6 bits). */
#define SHM_FILE_TAG   01600
#define SHM_SEAL_MASK  077

static long raw_fstat(int fd, struct stat *st)
{
	return TAWC_RAW(TAWC_SYS_fstat, fd, (long)st, 0, 0, 0, 0);
}

static int in_list(int fd, const int *fds, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (fds[i] == fd) return 1;
	return 0;
}

/* Scan /proc/self/fd for fds naming (dev, ino). With `out`, collect
 * them (up to `cap`; -E2BIG past it) and return the count; without,
 * return 1 if one outside `fds` exists. -errno if the scan failed.
 * `buf` is one scratch buffer. */
static long scan_fds(const int *fds, size_t nfds, unsigned long dev,
		     unsigned long ino, int *out, size_t cap, char *buf)
{
	long dfd = tawc_openat(AT_FDCWD, "/proc/self/fd",
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (dfd < 0) return dfd;
	long found = 0;
	for (;;) {
		long n = tawc_getdents64((int)dfd, buf,
					 TAWCROOT_PATH_SCRATCH_SIZE);
		if (n <= 0) {
			if (n < 0) found = n;
			break;
		}
		long off = 0;
		/* linux_dirent64: d_reclen u16 at +16, d_name at +19. */
		while (off + 19 < n) {
			unsigned short reclen;
			memcpy(&reclen, buf + off + 16, sizeof reclen);
			if (reclen < 20 || off + reclen > n) break;
			const char *nm = buf + off + 19;
			off += reclen;
			if (nm[0] < '0' || nm[0] > '9') continue;
			long k = tawc_parse_long(nm);
			if (k < 0 || k == dfd || in_list((int)k, fds, nfds))
				continue;
			struct stat st;
			if (raw_fstat((int)k, &st) != 0 || st.st_dev != dev ||
			    st.st_ino != ino)
				continue;
			if (!out) {
				found = 1;
				goto out;
			}
			if ((size_t)found >= cap) {
				found = TAWC_E2BIG;
				goto out;
			}
			out[found++] = (int)k;
		}
	}
out:
	tawc_close((int)dfd);
	return found;
}

/* 1 if /proc/self/maps has a mapping of (dev, ino), 0 if none,
 * -errno on failure. Line shape: "range perms offset MAJ:MIN inode
 * path"; parsed as a stream so lines may straddle reads. */
static long maps_has_inode(unsigned long dev, unsigned long ino, char *buf)
{
	unsigned long want_maj = ((dev >> 8) & 0xfff) |
				 ((dev >> 32) & ~0xfffUL);
	unsigned long want_min = (dev & 0xff) | ((dev >> 12) & ~0xffUL);
	long fd = tawc_openat(AT_FDCWD, "/proc/self/maps",
			      O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) return fd;
	long found = 0;
	int field = 0, prev_space = 0, colon = 0;
	unsigned long maj = 0, min = 0, in = 0;
	for (;;) {
		long n = tawc_read((int)fd, buf, TAWCROOT_PATH_SCRATCH_SIZE);
		if (n <= 0) {
			if (n < 0) found = n;
			break;
		}
		for (long i = 0; i < n; i++) {
			char c = buf[i];
			if (c == '\n') {
				if (field >= 4 && in == ino &&
				    maj == want_maj && min == want_min) {
					found = 1;
					goto out;
				}
				field = prev_space = colon = 0;
				maj = min = in = 0;
				continue;
			}
			if (field > 4) continue;
			if (c == ' ') {
				if (!prev_space) field++;
				prev_space = 1;
				continue;
			}
			prev_space = 0;
			if (field == 3) {
				if (c == ':') { colon = 1; continue; }
				unsigned long d =
					(c >= '0' && c <= '9') ? (unsigned long)(c - '0') :
					(c >= 'a' && c <= 'f') ? (unsigned long)(c - 'a' + 10) :
					(unsigned long)(c - 'A' + 10);
				if (colon) min = min * 16 + d;
				else maj = maj * 16 + d;
			} else if (field == 4) {
				in = in * 10 + (unsigned long)(c - '0');
			}
		}
	}
out:
	tawc_close((int)fd);
	return found;
}

/* Copy `size` bytes src → dst, skipping all-zero chunks (dst was
 * ftruncated to size, so holes read back as zeros). */
static long copy_contents(int src, int dst, long size, char *buf)
{
	long r = TAWC_RAW(TAWC_SYS_ftruncate, dst, size, 0, 0, 0, 0);
	if (r < 0) return r;
	for (long off = 0; off < size; ) {
		long n = tawc_pread64(src, buf, TAWCROOT_PATH_SCRATCH_SIZE,
				      off);
		if (n < 0) return n;
		if (n == 0) break;
		int zero = 1;
		for (long i = 0; i < n; i++)
			if (buf[i]) { zero = 0; break; }
		if (!zero) {
			long w = TAWC_RAW(TAWC_SYS_pwrite64, dst, (long)buf,
					  n, off, 0, 0);
			if (w != n) return w < 0 ? w : TAWC_EIO;
		}
		off += n;
	}
	return 0;
}

static long fds_with_inode(unsigned long dev, unsigned long ino, int *out,
			   size_t cap, char *buf)
{
	return scan_fds(0, 0, dev, ino, out, cap, buf);
}

/* A file holding a copy of memfd `src`: an unnamed O_TMPFILE, tagged
 * with `src`'s seals. Refuses (-EBUSY) while `src`'s memfd is mapped
 * here: the mapping would keep the old object. Returns the file's fd
 * or -errno. `buf` is one scratch buffer. */
static long migrate_prepare(int src, char *buf)
{
	struct stat st;
	long r = raw_fstat(src, &st);
	if (r < 0) return r;
	/* Memfds (shmem) answer F_GET_SEALS; plain files EINVAL. */
	long seals = tawc_fcntl(src, F_GET_SEALS, 0);
	if (seals < 0) return seals;
	int root_fd = tawcroot_view_rootfs_fd();
	if (root_fd < 0) return TAWC_ENOENT;
	r = maps_has_inode(st.st_dev, st.st_ino, buf);
	if (r != 0) return r > 0 ? TAWC_EBUSY : r;

	/* Unnamed, so nothing to unlink or sweep; both dirs are
	 * app-private (the guest can't see the inode by name). Prefer the
	 * store's tmp/: the rootfs root may deny the owner write (Arch
	 * ships `/` 0555) and O_TMPFILE needs it. */
	long tf = TAWC_ENOENT;
	long sd = tawcroot_linkstore_tmp_dirfd();
	if (sd >= 0)
		tf = tawc_openat((int)sd, ".",
				 TAWC_O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
	if (tf < 0)
		tf = tawc_openat(root_fd, ".",
				 TAWC_O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
	if (tf < 0) return tf;
	r = TAWC_RAW(TAWC_SYS_fchmod, tf,
		     SHM_FILE_TAG | (seals & SHM_SEAL_MASK), 0, 0, 0, 0);
	if (r == 0 && st.st_size > 0)
		r = copy_contents(src, (int)tf, (long)st.st_size, buf);
	if (r < 0) {
		tawc_close((int)tf);
		return r;
	}
	return tf;
}

/* Put file `tf` in place of each of `fds` that still names segment
 * `seg`, so holders keep their numbers: each gets its own description
 * of the file with its old access mode, status flags, offset and
 * CLOEXEC. All replacements are made first: a failure changes nothing.
 * Closes `tf`. 0 or -errno. */
__attribute__((noinline))
static long migrate_commit(int tf, const int *fds, size_t n,
			   const struct stat *seg)
{
	int d[64], cl[64];
	size_t m = 0;
	long r = 0;
	if (n > 64) r = TAWC_E2BIG;
	for (size_t i = 0; i < n && r == 0; i++) {
		struct stat st;
		d[i] = -1;
		if (raw_fstat(fds[i], &st) != 0 || st.st_dev != seg->st_dev ||
		    st.st_ino != seg->st_ino)
			continue;      /* not the segment (any more) */
		long fl = tawc_fcntl(fds[i], F_GETFL, 0);
		long fdfl = tawc_fcntl(fds[i], F_GETFD, 0);
		long off = tawc_lseek(fds[i], 0, 1 /* SEEK_CUR */);
		long x = fl < 0 ? fl : proc_reopen(tf, (int)fl);
		if (x < 0) x = tawc_fcntl(tf, F_DUPFD_CLOEXEC, 0);
		if (x < 0) {
			r = x;
			break;
		}
		if (fl >= 0) (void)tawc_fcntl((int)x, F_SETFL, fl);
		if (off > 0) (void)tawc_lseek((int)x, off, 0 /* SEEK_SET */);
		d[i] = (int)x;
		cl[i] = fdfl >= 0 && (fdfl & FD_CLOEXEC);
		m = i + 1;
	}
	if (r == 0) m = n;
	for (size_t i = 0; i < m; i++) {
		if (d[i] < 0) continue;
		struct stat st;
		if (r == 0 && raw_fstat(fds[i], &st) == 0 &&
		    st.st_dev == seg->st_dev && st.st_ino == seg->st_ino)
			(void)TAWC_RAW(TAWC_SYS_dup3, d[i], fds[i],
				       cl[i] ? O_CLOEXEC : 0, 0, 0, 0);
		tawc_close(d[i]);
	}
	tawc_close(tf);
	return r;
}

long tawcroot_shm_migrate_guest_memfd(int fd)
{
	if (fd < 0 || tawcroot_fd_is_reserved(fd)) return TAWC_EBADF;
	/* Only the guest's own memfds (tmpfs files also answer
	 * F_GET_SEALS); a /dev/shm segment is the broker's, which would
	 * keep serving the memfd. */
	static const char broker_seg[] = "/memfd:" IPC_PSHM_MEMFD_NAME;
	char path[32], link[sizeof broker_seg];
	long r = tawc_proc_fd_path(path, sizeof path, fd, 0);
	if (r < 0) return r;
	r = tawc_readlinkat(AT_FDCWD, path, link, sizeof link);
	if (r < 0) return r;
	if (r < 7 || memcmp(link, "/memfd:", 7) != 0) return TAWC_EINVAL;
	/* "/memfd:tawcroot-shm" then " (deleted)" or the end. */
	if (r >= (long)sizeof broker_seg - 1 &&
	    memcmp(link, broker_seg, sizeof broker_seg - 1) == 0 &&
	    (r == (long)sizeof broker_seg - 1 ||
	     link[sizeof broker_seg - 1] == ' '))
		return TAWC_EBUSY;
	struct stat st;
	r = raw_fstat(fd, &st);
	if (r < 0) return r;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	int fds[1] = { fd };
	r = scan_fds(fds, 1, st.st_dev, st.st_ino, 0, 0, scratch->buf[0]);
	if (r != 0) return r > 0 ? TAWC_EBUSY : r;
	long tf = migrate_prepare(fd, scratch->buf[0]);
	if (tf < 0) return tf;
	return migrate_commit((int)tf, fds, 1, &st);
}

int tawcroot_shm_seal_fcntl(int fd, int op, long arg, long *ret)
{
	if (op != F_ADD_SEALS && op != F_GET_SEALS) return 0;
	struct stat st;
	if (raw_fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_nlink != 0 || (st.st_mode & 07700) != SHM_FILE_TAG)
		return 0;
	long cur = (long)(st.st_mode & SHM_SEAL_MASK);
	if (op == F_GET_SEALS) {
		*ret = cur;
		return 1;
	}
	/* Kernel order: fd must be writable, known bits, not sealed. */
	long fl = tawc_fcntl(fd, F_GETFL, 0);
	if (fl < 0)
		*ret = fl;
	else if ((fl & O_ACCMODE) == O_RDONLY)
		*ret = TAWC_EPERM;
	else if ((unsigned long)arg & ~(unsigned long)SHM_SEAL_MASK)
		*ret = TAWC_EINVAL;
	else if (cur & F_SEAL_SEAL)
		*ret = TAWC_EPERM;
	else
		*ret = TAWC_RAW(TAWC_SYS_fchmod, fd,
				SHM_FILE_TAG | cur | arg, 0, 0, 0, 0);
	return 1;
}

/* ---------- stat / statx synthesis ---------- */

void tawcroot_shm_statx_dir(struct statx *out, unsigned int mask)
{
	memset(out, 0, sizeof *out);
	out->stx_mode = (uint16_t)(S_IFDIR | 01777);
	out->stx_nlink = 2;
	out->stx_uid = 0;
	out->stx_gid = 0;
	/* No STATX_SIZE: stx_size is 0 and a directory has no meaningful
	 * size — advertising the bit while leaving the field 0 is a lie
	 * the guest can observe. */
	out->stx_mask = STATX_TYPE | STATX_MODE | STATX_NLINK |
			STATX_UID | STATX_GID;
	/* Mount id: the synthetic dir has no backing fd, but its
	 * "contents" are memfds, and every memfd lives on the kernel's
	 * one internal shm_mnt — so a throwaway probe memfd yields the
	 * id the entries report, and one probe serves the process
	 * lifetime. Without it, systemd chase()ing into /dev/shm
	 * EUNATCHes at the dir step (see tawcroot_statx_fill_mnt_id).
	 * Two flags, not a 0-means-unprobed sentinel: shm_mnt is
	 * kernel-internal and its id genuinely can be 0. Racing probers
	 * all store identical values, so the unordered writes are
	 * benign. */
	if (mask & (STATX_MNT_ID | STATX_MNT_ID_UNIQUE)) {
		static uint64_t shm_mnt_id_cache;
		static int shm_mnt_id_known;
		if (!shm_mnt_id_known) {
			long pfd = tawc_memfd_create("tawcroot-mntid-probe",
						     MFD_CLOEXEC);
			if (pfd < 0) return;
			struct statx px;
			memset(&px, 0, sizeof px);
			tawcroot_statx_fill_mnt_id((int)pfd, 0, STATX_MNT_ID,
						   &px);
			(void)tawc_close((int)pfd);
			if (!(px.stx_mask & STATX_MNT_ID)) return;
			shm_mnt_id_cache = px.stx_mnt_id;
			shm_mnt_id_known = 1;
		}
		out->stx_mnt_id = shm_mnt_id_cache;
		out->stx_mask |= STATX_MNT_ID;
	}
}

/* The segment behind `name` (not counted as an open), its mode and
 * its number of names. */
static long peek(const char *name, uint32_t *mode, uint32_t *nlink)
{
	if (!name) return TAWC_EINVAL;
	int fd = -1;
	int64_t v[2] = { 0, 0 };
	long r = broker(IPC_OP_PSHM_PEEK, 0, 0, name, name_len(name), &fd, v);
	if (r < 0) return r;
	if (fd < 0) return TAWC_EIO;
	*mode = (uint32_t)v[0] & 07777;
	*nlink = (uint32_t)v[1];
	return fd;
}

long tawcroot_shm_stat_name(const char *name, struct stat *out)
{
	uint32_t mode, nlink;
	long fd = peek(name, &mode, &nlink);
	if (fd < 0) return fd;
	memset(out, 0, sizeof *out);
	long rv = TAWC_RAW(TAWC_SYS_fstatat, fd, (long)"", (long)out,
			   AT_EMPTY_PATH, 0, 0);
	tawc_close((int)fd);
	if (rv < 0) return rv;
	out->st_mode = S_IFREG | mode;
	out->st_nlink = nlink;
	out->st_uid = 0;
	out->st_gid = 0;
	return 0;
}

long tawcroot_shm_statx_name(const char *name, struct statx *out,
			     unsigned int mask)
{
	uint32_t mode, nlink;
	long fd = peek(name, &mode, &nlink);
	if (fd < 0) return fd;
	memset(out, 0, sizeof *out);
	long rv = tawc_statx((int)fd, "", AT_EMPTY_PATH, mask, out);
	if (rv == 0) {
		out->stx_mode = (uint16_t)(S_IFREG | mode);
		out->stx_nlink = nlink;
		out->stx_uid = 0;
		out->stx_gid = 0;
		out->stx_mask |= STATX_TYPE | STATX_MODE | STATX_UID |
				 STATX_GID;
		/* Pre-5.8 kernels return no STATX_MNT_ID for the memfd;
		 * systemd chase()ing into /dev/shm EUNATCHes without one
		 * (see tawcroot_statx_fill_mnt_id). */
		tawcroot_statx_fill_mnt_id((int)fd, NULL, mask, out);
	}
	tawc_close((int)fd);
	return rv;
}

long tawcroot_shm_access_dir(void)
{
	return 0;
}

long tawcroot_shm_access_name(const char *name)
{
	uint32_t mode, nlink;
	long fd = peek(name, &mode, &nlink);
	if (fd < 0) return fd;
	tawc_close((int)fd);
	return 0;
}
