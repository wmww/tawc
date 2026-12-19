/* Path-bearing fs handlers and the plumbing they share
 * (syscalls_fs_internal.h). Each fetches the guest path once, translates
 * it to (base fd, suffix) through the view and issues the *at syscall on
 * that. Siblings: syscalls_stat.c, syscalls_link.c, syscalls_xattr.c,
 * syscalls_legacy_x86.c (x86_64 non-*at aliases).
 *
 * No openat2/RESOLVE_IN_ROOT: with a bind src as base fd it would re-root
 * absolute symlink targets at the bind, breaking links into another bind
 * (/system/lib64/libc.so → /apex/...; notes/tawcroot/path-translation.md
 * "Translation rules"). The translator resolves every
 * in-view symlink instead. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "identity.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_scratch.h"
#include "proc_shadow.h"
#include "raw_sys.h"
#include "rescue.h"
#include "resume.h"
#include "rescue.h"
#include "shm.h"
#include "syscalls_fs.h"
#include "syscalls_fs_internal.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"
#include "usercopy.h"

/* ---- shared plumbing ------------------------------------------------ */

/* Callers classify the fetched copy, so a racing guest thread can't swap
 * the path between classification and translation. */
int tawcroot_fs_classify_shm(const char *local_path, const char **name_out)
{
	*name_out = tawcroot_shm_match(local_path);
	if (*name_out) return SHM_PEEK_NAME;
	if (tawcroot_shm_is_dir(local_path)) return SHM_PEEK_DIR;
	return SHM_PEEK_NONE;
}

/* The fd-relative retry matters: fstatat(proc_dirfd, "version") would
 * otherwise reach the denied inode. The composed form uses buf[2]. */
int tawcroot_fs_proc_shadow_classify_at(struct tawcroot_path_scratch *scratch,
					int dirfd, const char *path)
{
	int kind = tawcroot_proc_shadow_classify(path);
	if (kind != TAWCROOT_PROC_SHADOW_NONE) return kind;
	if (dirfd == AT_FDCWD || path[0] == '/' ||
	    !tawcroot_could_be_proc_relative(path))
		return TAWCROOT_PROC_SHADOW_NONE;
	char *composed = scratch->buf[2];
	if (tawcroot_compose_fd_relative(dirfd, path, composed,
					 TAWCROOT_PATH_SCRATCH_SIZE) <= 0)
		return TAWCROOT_PROC_SHADOW_NONE;
	return tawcroot_proc_shadow_classify(composed);
}

long tawcroot_fs_fetch_path(struct tawcroot_path_scratch *scratch, int slot,
			    const char *guest_path)
{
	long n = tawc_copy_string_from_guest(scratch->buf[slot],
					     TAWCROOT_PATH_SCRATCH_SIZE,
					     guest_path);
	return n < 0 ? n : 0;
}

/* One byte: a short string copy would ENAMETOOLONG any real path. */
long tawcroot_fs_path_is_empty(const char *gpath)
{
	if (!gpath) return 1;
	char first = -1;
	long pe = tawc_copy_from_guest(&first, 1, gpath);
	if (pe < 0) return pe;
	return first == 0;
}

static long translate_abs(const char *abs, tawcroot_path_mode mode,
			  tawcroot_path_intent intent, struct fs_path *out)
{
	char *suffix = (char *)out->path;
	tawcroot_path_result r = tawcroot_path_translate(
		abs, suffix, TAWCROOT_PATH_SCRATCH_SIZE, mode, intent);
	if (r.err) return r.err;
	out->fd      = r.base_fd;
	out->is_root = (suffix[0] == 0);
	out->ro      = r.ro;
	return 0;
}

/* A dirfd too deep for /proc to name (fts walkers: rm -rf, find, cp -r
 * past PATH_MAX). With no guest path to fold, the kernel resolves off
 * the dirfd, but only names that stay in the view: `..` climbing no
 * further than the level tawcroot_fd_deep_owner vouched for, and no
 * symlink component it would follow. The check is racy against a guest
 * swapping a symlink in (not a sandbox: overview.md). 1: pass through
 * as an out-of-view dirfd; 0 with `*ro` set; -errno. */
static long deep_dirfd_check(int dirfd, char *rel, tawcroot_path_mode mode,
			     int *ro)
{
	long k = tawcroot_fd_deep_owner(dirfd, ro);
	if (k == TAWC_ENOENT) return 1;
	if (k < 0) return TAWC_ENAMETOOLONG;
	long depth = 0;
	size_t i = 0;
	for (;;) {
		while (rel[i] == '/') i++;
		if (!rel[i]) return 0;
		size_t start = i;
		while (rel[i] && rel[i] != '/') i++;
		size_t len = i - start;
		if (len == 1 && rel[start] == '.') continue;
		if (len == 2 && rel[start] == '.' && rel[start + 1] == '.') {
			if (--depth < -k) return TAWC_ENAMETOOLONG;
			continue;
		}
		depth++;
		/* A trailing '/' follows the leaf in every mode. */
		if (!rel[i] && mode != TAWCROOT_PATH_FOLLOW) return 0;
		char saved = rel[i];
		rel[i] = 0;
		char c;
		long n = TAWC_RAW(TAWC_SYS_readlinkat, dirfd, (long)rel, (long)&c,
				  1, 0, 0);
		rel[i] = saved;
		if (n >= 0) return TAWC_ENAMETOOLONG;
		if (n != TAWC_EINVAL) return 0;  /* the kernel reports it */
	}
}

/* Relative paths off a real dirfd are lifted to guest-absolute through
 * the dirfd's /proc link and fully translated, so `..` clamps at the
 * view root and in-view absolute symlinks never resolve against the host
 * (systemd's path_is_root_at, resolv.conf → /run). The lift follows the
 * dirfd's current path, so a renamed-away dirfd diverges from inode
 * resolution — the same trade proot makes. */
long tawcroot_fs_translate_local(struct tawcroot_path_scratch *scratch,
				 int slot, int dirfd, tawcroot_path_mode mode,
				 tawcroot_path_intent intent,
				 struct fs_path *out)
{
	char *path_buf = scratch->buf[slot];
	char *suffix   = scratch->buf[slot + 1];
	out->path = suffix;
	out->ro   = 0;
	/* The kernel ignores dirfd for absolute paths, even invalid ones. */
	if (dirfd == AT_FDCWD || path_buf[0] == '/')
		return translate_abs(path_buf, mode, intent, out);

	/* Reserved fds are EBADF (fdtab.h), never anchors. */
	if (tawcroot_fd_is_reserved(dirfd)) return TAWC_EBADF;
	if (path_buf[0]) {
		TAWCROOT_PATH_SCRATCH_AUTO(lift);
		char *abs = lift->buf[0];
		long al = tawcroot_fd_to_guest_abs(dirfd, abs,
						   TAWCROOT_PATH_SCRATCH_SIZE);
		if (al >= 0) {
			long je = tawcroot_path_join(
				abs, TAWCROOT_PATH_SCRATCH_SIZE, path_buf);
			return je ? je : translate_abs(abs, mode, intent, out);
		}
		/* Only a dirfd outside the view (or closed: ENOENT) or a
		 * non-path fd (EINVAL — the kernel's ENOTDIR/EBADF must
		 * win) passes through; any other lift failure on an in-view
		 * dirfd would let `..` and absolute symlinks reach the host
		 * root. */
		if (al == TAWC_ENAMETOOLONG) {
			int ro = 0;
			long de = deep_dirfd_check(dirfd, path_buf, mode, &ro);
			if (de < 0) return de;
			int write = intent != TAWCROOT_PATH_INTENT_READ ||
				    mode == TAWCROOT_PATH_PARENT_CREATE ||
				    mode == TAWCROOT_PATH_PARENT_REMOVE;
			if (de == 0 && ro && write) return TAWC_EROFS;
			out->ro = de == 0 && ro;
		} else if (al != TAWC_ENOENT && al != TAWC_EINVAL) {
			return al;
		}
	}
	/* The kernel resolves off the dirfd. An empty path stays empty
	 * (is_root 0) so the kernel's own empty-path semantics apply. */
	long ce = tawc_str_copy(suffix, TAWCROOT_PATH_SCRATCH_SIZE, path_buf);
	if (ce < 0) return ce;
	out->fd      = dirfd;
	out->is_root = 0;
	/* The one route the translator never sees. */
	tawcroot_rescue_note(dirfd, suffix);
	return 0;
}

long tawcroot_fs_translate_at(struct tawcroot_path_scratch *scratch, int slot,
			      int dirfd, const char *guest_path,
			      tawcroot_path_mode mode,
			      tawcroot_path_intent intent, struct fs_path *out)
{
	long e = tawcroot_fs_fetch_path(scratch, slot, guest_path);
	if (e) return e;
	return tawcroot_fs_translate_local(scratch, slot, dirfd, mode, intent,
					   out);
}

long tawcroot_fs_proc_path(struct tawcroot_path_scratch *scratch, int fd,
			   const char *suffix)
{
	long n = tawc_proc_fd_path(scratch->buf[2], TAWCROOT_PATH_SCRATCH_SIZE,
				   fd, suffix);
	return n < 0 ? n : 0;
}

/* Read-only binds, fd residue: the path layer refuses every write
 * spelled as a path, the kernel refuses writes through read-only fds;
 * what is left is metadata writes through an fd opened read-only from
 * an RO bind. The verdict is the fd's /proc link against the RO bind
 * srcs, so inherited and SCM_RIGHTS fds are covered too; AT_FDCWD is
 * the kernel cwd. `opath_passes`: callers whose syscall EBADFs an
 * O_PATH fd let the kernel say so. */
int tawcroot_fs_fd_in_ro_bind(int fd, int opath_passes)
{
	if (!tawcroot_view_has_ro()) return 0;
	if (opath_passes && fd != AT_FDCWD) {
		long fl = tawc_fcntl(fd, F_GETFL, 0);
		if (fl >= 0 && (fl & O_PATH)) return 0;
	}
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *hostp = scratch->buf[0];
	long n;
	if (fd == AT_FDCWD) {
		/* Counts the NUL; "(unreachable)" isn't absolute. */
		n = TAWC_RAW(TAWC_SYS_getcwd, (long)hostp,
			     TAWCROOT_PATH_SCRATCH_SIZE, 0, 0, 0, 0) - 1;
		if (n <= 0 || hostp[0] != '/') return 0;
	} else {
		n = tawcroot_proc_fd_to_host_path(fd, hostp,
						  TAWCROOT_PATH_SCRATCH_SIZE);
	}
	if (n <= 0) return 0;
	return tawcroot_host_path_in_ro_bind(hostp, (size_t)n);
}

int tawcroot_fs_emulated_leaf(const struct fs_path *t,
			      char tok[TAWCROOT_LINK_TOKEN_MAX])
{
	if (!t->path[0]) return 0;
	if (tawcroot_store_link_fd < 0 &&
	    tawcroot_linkstore_state() != TAWCROOT_STORE_LATENT)
		return 0;
	if (tawcroot_link_leaf_token(t->fd, t->path, tok,
				     TAWCROOT_LINK_TOKEN_MAX) != 1)
		return 0;
	return tawcroot_linkstore_latent_upgrade() >= 0;
}

/* Fake root never sees a permission error from metadata writes (proot's
 * fake_id0): sshd chmods its pty, which SELinux denies. A guest that
 * really dropped privileges keeps the error. */
static long fake_root_swallow(long rv)
{
	if ((rv == TAWC_EPERM || rv == TAWC_EACCES) &&
	    tawcroot_identity_euid() == 0)
		return 0;
	return rv;
}

static tawcroot_path_mode follow_mode(int nofollow)
{
	return nofollow ? TAWCROOT_PATH_NOFOLLOW : TAWCROOT_PATH_FOLLOW;
}

/* ---- open ----------------------------------------------------------- */

/* O_CREAT|O_EXCL never follows the leaf (an existing symlink, dangling
 * or not, is EEXIST), so the leaf reaches the kernel unresolved. Plain
 * O_CREAT follows it and creates at a dangling target: our resolver must
 * walk it, or the kernel would chase an absolute target off the view. */
static tawcroot_path_mode openat_mode(int flags)
{
	if (flags & O_NOFOLLOW) return TAWCROOT_PATH_NOFOLLOW;
	if ((flags & O_CREAT) && (flags & O_EXCL))
		return TAWCROOT_PATH_PARENT_CREATE;
	return TAWCROOT_PATH_FOLLOW;
}

tawcroot_path_intent tawcroot_openat_intent(int flags)
{
	if (flags & O_PATH) return TAWCROOT_PATH_INTENT_READ;
	if (flags & O_CREAT) return TAWCROOT_PATH_INTENT_CREATE;
	if ((flags & O_ACCMODE) != O_RDONLY)
		return TAWCROOT_PATH_INTENT_WRITE;
	if (flags & O_TRUNC)
		return TAWCROOT_PATH_INTENT_WRITE;
	return TAWCROOT_PATH_INTENT_READ;
}

/* Open the OBJECT behind an emulated NOFOLLOW leaf with the guest's
 * flags minus O_CREAT/O_EXCL; ENOENT when `t` is not an emulated name
 * or the object is gone (the name then keeps plain-symlink behavior). */
static long open_emulated_leaf(const struct fs_path *t, int flags, int mode)
{
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if (!tawcroot_fs_emulated_leaf(t, tok)) return TAWC_ENOENT;
	return tawc_openat(tawcroot_store_link_fd, tok,
			   flags & ~(O_CREAT | O_EXCL), mode);
}

/* Opens that can wait without bound: a FIFO (for a peer) or a char
 * device (a tty's carrier, a driver's own wait), without O_NONBLOCK.
 * One fstatat probe on the opens that can reach an existing object;
 * the rest pay nothing. A FIFO swapped in after the probe opens in the
 * handler, as before. */
static int open_may_block(int fd, const char *p, int flags)
{
	if (flags & (O_NONBLOCK | O_PATH | O_DIRECTORY)) return 0;
	if ((flags & TAWC_O_TMPFILE) == TAWC_O_TMPFILE) return 0;
	if ((flags & O_CREAT) && (flags & O_EXCL)) return 0;
	struct stat st;
	if (TAWC_RAW(TAWC_SYS_fstatat, fd, (long)p, (long)&st,
		     (flags & O_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0, 0, 0) != 0)
		return 0;
	/* Memory devices (null, zero, random, ...) never wait. */
	if (S_ISCHR(st.st_mode) && ((st.st_rdev >> 8) & 0xfff) == 1)
		return 0;
	return S_ISFIFO(st.st_mode) || S_ISCHR(st.st_mode);
}

struct open_scratch {
	uint32_t erofs_creat_retry;
	char     path[TAWCROOT_HANDOFF_SCRATCH_MAX - sizeof(uint32_t)];
};

static long open_post(ucontext_t *uc, long rv,
		      const tawcroot_syscall_args *orig, void *scratch,
		      size_t len)
{
	const struct open_scratch *sc = scratch;
	if (rv == TAWC_EACCES) return tawcroot_rescue_retry(orig, uc, rv);
	if (len >= sizeof sc->erofs_creat_retry && sc->erofs_creat_retry &&
	    rv == TAWC_ENOENT)
		return TAWC_EROFS;
	return rv;
}

/* Hand the open off (resume.h); 0 when it doesn't fit or there is no
 * slot, and the open completes in the handler. */
static long open_handoff(ucontext_t *uc, const struct fs_path *t,
			 const char *p, int flags, int mode, int erofs_retry)
{
	size_t n = 0;
	while (p[n]) n++;
	if (n >= sizeof(((struct open_scratch *)0)->path)) return 0;
	struct tawc_handoff h;
	if (tawcroot_handoff_begin(&h) < 0) return 0;
	struct open_scratch *sc = h.scratch;
	sc->erofs_creat_retry = (uint32_t)erofs_retry;
	for (size_t i = 0; i <= n; i++) sc->path[i] = p[i];
	const long a[6] = { t->fd, (long)(uintptr_t)sc->path, flags, mode,
			    0, 0 };
	return tawcroot_handoff_commit(uc, &h, TAWC_SYS_openat, a,
				       TAWC_HANDOFF_POST_OPEN,
				       offsetof(struct open_scratch, path) +
					       n + 1);
}

static long handle_openat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	int dirfd = (int)args->a;
	int flags = (int)args->c;
	int mode  = (int)args->d;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *path = scratch->buf[0];
	long e = tawcroot_fs_fetch_path(scratch, 0,
					(const char *)(uintptr_t)args->b);
	if (e) return e;

	/* Shadowed /proc files (proc_shadow.h), plain read opens only: other
	 * shapes get the kernel's ENOTDIR / O_PATH behavior. The memfds are
	 * CLOEXEC; drop it unless asked, like a real /proc open. */
	if ((flags & (O_ACCMODE | O_DIRECTORY | O_PATH)) == O_RDONLY) {
		int kind = tawcroot_fs_proc_shadow_classify_at(scratch, dirfd,
								path);
		if (kind != TAWCROOT_PROC_SHADOW_NONE) {
			long shadow = tawcroot_proc_shadow_open(kind);
			if (shadow >= 0 && !(flags & O_CLOEXEC))
				(void)tawc_fcntl((int)shadow, F_SETFD, 0);
			return shadow;
		}
	}

	/* /dev/shm itself falls through to the translator's ENOENT. */
	const char *shm_name;
	if (tawcroot_fs_classify_shm(path, &shm_name) == SHM_PEEK_NAME)
		return tawcroot_shm_open(shm_name, flags, mode);

	/* Narrower-mode reopen of our own memfd via /proc/self/fd/<n>, for
	 * the retry below; parsed before translation reuses the scratch. */
	int self_fd = -1;
	if ((flags & O_ACCMODE) != O_RDWR && tawc_starts_with(path, "/proc/"))
		self_fd = tawcroot_proc_self_fd_num(path);

	struct fs_path t;
	e = tawcroot_fs_translate_local(scratch, 0, dirfd, openat_mode(flags),
					tawcroot_openat_intent(flags), &t);

	/* open(existing, O_RDONLY|O_CREAT) succeeds on a read-only fs; the
	 * classifier calls any O_CREAT a write. Retry as a read; ENOENT
	 * means the create was needed after all: EROFS. Also re-admits
	 * O_RDONLY|O_CREAT reopens of /proc/self/fd/<n>. */
	int erofs_creat_retry = 0;
	if (e == TAWC_EROFS && (flags & O_CREAT) &&
	    !(flags & (O_EXCL | O_TRUNC)) && (flags & O_ACCMODE) == O_RDONLY) {
		erofs_creat_retry = 1;
		flags &= ~O_CREAT;
		e = tawcroot_fs_translate_local(scratch, 0, dirfd,
						openat_mode(flags),
						TAWCROOT_PATH_INTENT_READ, &t);
		if (e == TAWC_ENOENT) return TAWC_EROFS;
	}
	if (e) return e;
	/* "." for a root: AT_EMPTY_PATH on openat is 6.6+. */
	const char *p = tawcroot_fs_arg(&t);

	/* Linkable O_TMPFILE (without O_EXCL) is created in the store's
	 * tmp/ so a later linkat can publish it by rename. O_EXCL stays a
	 * passthrough (exact nlink 0, linkat ENOENT); no store (EAGAIN)
	 * too, and its publish gets EXDEV. */
	if ((flags & TAWC_O_TMPFILE) == TAWC_O_TMPFILE &&
	    !(flags & (O_EXCL | O_CREAT)) &&
	    tawcroot_linkstore_state() != TAWCROOT_STORE_OFF &&
	    tawcroot_linkstore_state() != TAWCROOT_STORE_DEGRADED) {
		long tf = tawcroot_link_tmpfile_open(t.fd, p,
						     flags & ~TAWC_O_TMPFILE,
						     mode);
		if (tf != TAWC_EAGAIN) return tf;
	}

	/* O_CREAT through an emulated name: never mint an uncounted object
	 * behind a dangling token ("not linked yet"); a live one exists. */
	if (t.fd == tawcroot_store_link_fd && tawcroot_store_link_fd >= 0 &&
	    (flags & O_CREAT)) {
		struct stat probe;
		if (TAWC_RAW(TAWC_SYS_fstatat, t.fd, (long)p, (long)&probe,
			     AT_SYMLINK_NOFOLLOW, 0, 0) != 0)
			return TAWC_ENOENT;
		flags &= ~(O_CREAT | O_EXCL);
	}

	/* O_PATH|O_NOFOLLOW opens a symlink without ELOOP, so an emulated
	 * name is probed up front; the fd must name the shared object. */
	if ((flags & O_NOFOLLOW) && (flags & O_PATH)) {
		long ofd = open_emulated_leaf(&t, flags, mode);
		if (ofd != TAWC_ENOENT) return ofd;
	}

	/* Blocking opens wait in guest context. */
	if (open_may_block(t.fd, p, flags)) {
		long h = open_handoff(uc, &t, p, flags, mode, erofs_creat_retry);
		if (h != 0) return h;
	}

	long fd = tawc_openat(t.fd, p, flags, mode);

	/* SELinux denies opening the app's own memfds: migrate a still-
	 * private one to a file and retry (shm.h). */
	if (fd == TAWC_EACCES && self_fd >= 0 &&
	    tawcroot_shm_migrate_guest_memfd(self_fd) == 0)
		fd = tawc_openat(t.fd, p, flags, mode);

	/* Plain O_NOFOLLOW reacts to ELOOP: an emulated name opens its
	 * object keeping O_NOFOLLOW (a symlink object still ELOOPs). */
	if (fd == TAWC_ELOOP && (flags & O_NOFOLLOW)) {
		long ofd = open_emulated_leaf(&t, flags, mode);
		if (ofd != TAWC_ENOENT) return ofd;
	}
	if (erofs_creat_retry && fd == TAWC_ENOENT) return TAWC_EROFS;
	return fd;
}

/* ---- readlink ------------------------------------------------------- */

/* readlink's contract: min(bufsiz, len) bytes, no NUL. */
static long link_out(char *buf, int size, const char *src, size_t n)
{
	if (n > (size_t)size) n = (size_t)size;
	long ce = tawc_copy_to_guest(buf, src, n);
	return ce < 0 ? ce : (long)n;
}

static long handle_readlinkat(const tawcroot_syscall_args *args,
			      ucontext_t *uc)
{
	(void)uc;
	int dirfd = (int)args->a;
	char *buf = (char *)(uintptr_t)args->c;
	int size  = (int)args->d;
	/* The kernel checks bufsiz first. */
	if (size <= 0) return TAWC_EINVAL;
	if (!buf) return TAWC_EFAULT;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *path = scratch->buf[0];
	long e = tawcroot_fs_fetch_path(scratch, 0,
					(const char *)(uintptr_t)args->b);
	if (e) return e;

	/* /proc magic links: exe is the guest's exec path, not
	 * libtawcroot.so; cwd is reverse-translated (ENOENT outside the
	 * view, like getcwd); root is already "/". `link_cls` also marks
	 * another process's exe, which the equality substitution below must
	 * leave alone. */
	const char *cls = path;
	char *composed = scratch->buf[1];
	if (dirfd != AT_FDCWD && path[0] != '/' &&
	    tawcroot_could_be_proc_relative(path) &&
	    tawcroot_compose_fd_relative(dirfd, path, composed,
					 TAWCROOT_PATH_SCRATCH_SIZE) > 0)
		cls = composed;
	int link_cls = tawcroot_proc_link_classify(cls);
	if (link_cls == TAWCROOT_PROC_LINK_EXE_SELF &&
	    tawcroot_guest_exe_path_len > 0)
		return link_out(buf, size, tawcroot_guest_exe_path,
				tawcroot_guest_exe_path_len);
	if (link_cls == TAWCROOT_PROC_LINK_CWD) {
		char *cwd = scratch->buf[1];
		long cn = tawcroot_cwd_to_guest_abs(cwd,
						    TAWCROOT_PATH_SCRATCH_SIZE);
		return cn < 0 ? cn : link_out(buf, size, cwd, (size_t)cn);
	}

	struct fs_path t;
	e = tawcroot_fs_translate_local(scratch, 0, dirfd,
					TAWCROOT_PATH_NOFOLLOW,
					TAWCROOT_PATH_INTENT_READ, &t);
	if (e) return e;
	/* "/" or a bind root is a directory: EINVAL, not the kernel's
	 * ENOENT for "" (glibc realpath gives up on ENOENT). */
	if (t.is_root) return TAWC_EINVAL;

	/* Read the whole target into the dead path buffer: the fixups
	 * below need it untruncated (a half token must never leak). */
	char *lnk = scratch->buf[0];
	long n = tawc_readlinkat(t.fd, t.path, lnk, TAWCROOT_PATH_SCRATCH_SIZE);
	if (n < 0) return n;

	/* An emulated name is a regular file (EINVAL) and the token literal
	 * never reaches the guest; a symlink object forwards its target; a
	 * dangling token stays a plain symlink. */
	const char *tokp;
	int sfd;
	if (n > 0 && n < (long)TAWCROOT_PATH_SCRATCH_SIZE &&
	    (lnk[n] = 0, tawcroot_link_target_is_token(lnk, &tokp)) &&
	    (sfd = tawcroot_linkstore_latent_upgrade()) >= 0) {
		struct stat ost;
		long orv = TAWC_RAW(TAWC_SYS_fstatat, sfd, (long)tokp,
				    (long)&ost, AT_SYMLINK_NOFOLLOW, 0, 0);
		if (orv == 0 && !S_ISLNK(ost.st_mode)) return TAWC_EINVAL;
		if (orv == 0) {
			char tok[TAWCROOT_LINK_TOKEN_MAX];
			if (tawc_str_copy(tok, sizeof tok, tokp) < 0)
				return TAWC_EINVAL;
			n = tawc_readlinkat(sfd, tok, lnk,
					    TAWCROOT_PATH_SCRATCH_SIZE);
			if (n < 0) return n;
		}
	}
	/* Anything resolving to libtawcroot.so itself (readlinkat(O_PATH
	 * fd of /proc/self/exe, ""), /proc/self/fd/<n>) is our exe. */
	if (link_cls != TAWCROOT_PROC_LINK_EXE_OTHER &&
	    tawcroot_guest_exe_path_len > 0 &&
	    tawcroot_self_host_path_len > 0 &&
	    (size_t)n == tawcroot_self_host_path_len &&
	    memcmp(lnk, tawcroot_self_host_path,
		   tawcroot_self_host_path_len) == 0)
		return link_out(buf, size, tawcroot_guest_exe_path,
				tawcroot_guest_exe_path_len);
	/* /proc/<pid>/fd/<n> of an in-view fd names a host path:
	 * reverse-translate (Bun's realpath). Sockets, pipes and memfds
	 * pass verbatim. */
	if (link_cls == TAWCROOT_PROC_LINK_FD && n > 0 && lnk[0] == '/') {
		char *guest = scratch->buf[2];
		long gn = tawcroot_host_path_to_guest_abs(
			lnk, (size_t)n, guest, TAWCROOT_PATH_SCRATCH_SIZE);
		if (gn > 0) return link_out(buf, size, guest, (size_t)gn);
	}
	return link_out(buf, size, lnk, (size_t)n);
}

/* ---- access, cwd ---------------------------------------------------- */

static long handle_faccessat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int dirfd = (int)args->a;
	int mode  = (int)args->c;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	long e = tawcroot_fs_fetch_path(scratch, 0,
					(const char *)(uintptr_t)args->b);
	if (e) return e;
	/* Plain faccessat has no flags argument (args->d is junk).
	 * faccessat2 flags can't be honoured — Android traps NR 439, and
	 * faccessat ignores them — so ENOSYS sends libc to its own
	 * AT_EACCESS / AT_SYMLINK_NOFOLLOW emulation. */
	if (args->nr == TAWC_SYS_faccessat2 && (int)args->d != 0)
		return TAWC_ENOSYS;

	const char *shm_name;
	int kind = tawcroot_fs_classify_shm(scratch->buf[0], &shm_name);
	if (kind == SHM_PEEK_NAME) return tawcroot_shm_access_name(shm_name);
	if (kind == SHM_PEEK_DIR)  return tawcroot_shm_access_dir();
	kind = tawcroot_fs_proc_shadow_classify_at(scratch, dirfd,
						   scratch->buf[0]);
	if (kind != TAWCROOT_PROC_SHADOW_NONE)
		return tawcroot_proc_shadow_access(kind, mode);

	/* W_OK declares write intent: the kernel's access(W_OK) on a
	 * read-only fs is EROFS too. */
	struct fs_path t;
	e = tawcroot_fs_translate_local(scratch, 0, dirfd, TAWCROOT_PATH_FOLLOW,
					(mode & 2 /*W_OK*/)
					? TAWCROOT_PATH_INTENT_WRITE
					: TAWCROOT_PATH_INTENT_READ, &t);
	if (e) return e;
	return TAWC_RAW(TAWC_SYS_faccessat, t.fd, (long)tawcroot_fs_arg(&t),
			mode, 0, 0, 0);
}

static long handle_chdir(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, AT_FDCWD,
					  (const char *)(uintptr_t)args->a,
					  TAWCROOT_PATH_FOLLOW,
					  TAWCROOT_PATH_INTENT_READ, &t);
	if (e) return e;
	if (t.is_root) return TAWC_RAW(TAWC_SYS_fchdir, t.fd, 0, 0, 0, 0, 0);
	long fd = tawc_openat(t.fd, t.path, O_DIRECTORY | O_PATH | O_CLOEXEC, 0);
	if (fd < 0) return fd;
	long rv = TAWC_RAW(TAWC_SYS_fchdir, fd, 0, 0, 0, 0, 0);
	tawc_close((int)fd);
	return rv;
}

/* The kernel cwd reverse-translated (rootfs or bind). Outside the view
 * it is ENOENT rather than a leaked host path. Returns the length
 * including the NUL, like the kernel. */
static long handle_getcwd(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	char  *out = (char *)(uintptr_t)args->a;
	size_t cap = (size_t)args->b;
	if (!out) return TAWC_EFAULT;
	if (cap == 0) return TAWC_ERANGE;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *tmp = scratch->buf[1];
	long n = tawcroot_cwd_to_guest_abs(tmp, TAWCROOT_PATH_SCRATCH_SIZE);
	if (n < 0) return n;
	if ((size_t)n + 1 > cap) return TAWC_ERANGE;
	long ce = tawc_copy_to_guest(out, tmp, (size_t)n + 1);
	return ce < 0 ? ce : n + 1;
}

/* ---- create, metadata ----------------------------------------------- */

static long handle_mkdirat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, (int)args->a,
					  (const char *)(uintptr_t)args->b,
					  TAWCROOT_PATH_PARENT_CREATE,
					  TAWCROOT_PATH_INTENT_WRITE, &t);
	if (e) return e;
	return TAWC_RAW(TAWC_SYS_mkdirat, t.fd, (long)tawcroot_fs_arg(&t),
			args->c, 0, 0, 0);
}

/* An app-owned parent of suffix `p` under `fd`: a DAC denial there is
 * the rescue's to lift (rescue.h). */
static int parent_app_owned(struct tawcroot_path_scratch *scratch, int fd,
			    const char *p)
{
	char *parent = scratch->buf[2];
	if (tawc_str_copy(parent, TAWCROOT_PATH_SCRATCH_SIZE, p) < 0) return 0;
	char *slash = 0;
	for (char *q = parent; *q; q++)
		if (*q == '/') slash = q;
	if (slash) *slash = 0;
	struct stat st;
	long uid = tawc_getuid();
	return uid >= 0 &&
	       TAWC_RAW(TAWC_SYS_fstatat, fd, (long)(slash ? parent : "."),
			(long)&st, 0, 0, 0) == 0 &&
	       (long)st.st_uid == uid;
}

/* Device nodes need CAP_MKNOD, which apps never have; a refused one
 * under fake root becomes an empty regular file (proot's fake_id0), so
 * postinst/debootstrap /dev population proceeds and use fails later. A
 * refused placeholder too (a host-/dev bind) is swallowed, except an
 * EACCES in an app-owned dir, which goes to the rescue. Known limit:
 * overlay whiteouts (char 0:0) become plain files. */
static long handle_mknodat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	unsigned int mode = (unsigned int)args->c;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, (int)args->a,
					  (const char *)(uintptr_t)args->b,
					  TAWCROOT_PATH_PARENT_CREATE,
					  TAWCROOT_PATH_INTENT_WRITE, &t);
	if (e) return e;
	const char *p = tawcroot_fs_arg(&t);
	long rv = TAWC_RAW(TAWC_SYS_mknodat, t.fd, (long)p, args->c, args->d,
			   0, 0);
	unsigned int ifmt = mode & S_IFMT;
	/* Only a fake-root-swallowable device refusal gets a placeholder. */
	if ((ifmt != S_IFCHR && ifmt != S_IFBLK) || rv == 0 ||
	    fake_root_swallow(rv) != 0)
		return rv;
	long fd = TAWC_RAW(TAWC_SYS_openat, t.fd, (long)p,
			   O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
			   mode & 07777, 0, 0);
	if (fd == TAWC_EACCES && parent_app_owned(scratch, t.fd, p))
		return fd;
	if (fd < 0) return fake_root_swallow(fd);
	tawc_close((int)fd);
	return 0;
}

/* Modes matter inside the rootfs, so the chmod is really attempted. */
static long handle_fchmodat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, (int)args->a,
					  (const char *)(uintptr_t)args->b,
					  TAWCROOT_PATH_FOLLOW,
					  TAWCROOT_PATH_INTENT_WRITE, &t);
	if (e) return e;
	return fake_root_swallow(TAWC_RAW(TAWC_SYS_fchmodat, t.fd,
					  (long)tawcroot_fs_arg(&t), args->c,
					  0, 0, 0));
}

/* An RO-bind fd is EROFS before the swallow: root gets EROFS on a real
 * read-only fs too. */
static long handle_fchmod(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	if (tawcroot_fd_is_reserved(fd)) return TAWC_EBADF;
	if (tawcroot_fs_fd_in_ro_bind(fd, 1)) return TAWC_EROFS;
	return fake_root_swallow(TAWC_RAW(TAWC_SYS_fchmod, fd, args->b,
					  0, 0, 0, 0));
}

/* chown can't work for the app uid, so fake root only checks the fd
 * (EBADF for a closed or O_PATH one, like the kernel's fdget) and
 * reports success; a dropped guest gets the real chown. */
static long handle_fchown(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	if (tawcroot_fd_is_reserved(fd)) return TAWC_EBADF;
	if (tawcroot_fs_fd_in_ro_bind(fd, 1)) return TAWC_EROFS;
	if (tawcroot_identity_euid() != 0)
		return TAWC_RAW(TAWC_SYS_fchown, fd, args->b, args->c,
				0, 0, 0);
	long fl = tawc_fcntl(fd, F_GETFL, 0);
	if (fl < 0) return fl;
	return (fl & O_PATH) ? TAWC_EBADF : 0;
}

static long handle_fchownat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int dirfd = (int)args->a;
	const char *gpath = (const char *)(uintptr_t)args->b;
	int flags = (int)args->e;
	int priv = tawcroot_identity_euid() == 0;
	struct stat probe;

	if (flags & AT_EMPTY_PATH) {
		long empty = tawcroot_fs_path_is_empty(gpath);
		if (empty < 0) return empty;
		if (empty) {
			if (tawcroot_fd_is_reserved(dirfd)) return TAWC_EBADF;
			/* O_PATH fds work here, unlike fchown. */
			if (tawcroot_fs_fd_in_ro_bind(dirfd, 0)) return TAWC_EROFS;
			if (!priv)
				return TAWC_RAW(TAWC_SYS_fchownat, dirfd,
						(long)"", args->c, args->d,
						flags, 0);
			long rv = TAWC_RAW(TAWC_SYS_fstatat, dirfd, (long)"",
					   (long)&probe, AT_EMPTY_PATH, 0, 0);
			return rv < 0 ? rv : 0;
		}
	}

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, dirfd, gpath,
					  follow_mode(flags & AT_SYMLINK_NOFOLLOW),
					  TAWCROOT_PATH_INTENT_WRITE, &t);
	if (e) return e;
	int sflags = (flags & AT_SYMLINK_NOFOLLOW) |
		     (t.is_root ? AT_EMPTY_PATH : 0);
	/* A real NOFOLLOW chown of an emulated name targets the object; the
	 * fake-root probe is right against the name itself. */
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if (!priv && (flags & AT_SYMLINK_NOFOLLOW) &&
	    tawcroot_fs_emulated_leaf(&t, tok)) {
		long rv = TAWC_RAW(TAWC_SYS_fchownat, tawcroot_store_link_fd,
				   (long)tok, args->c, args->d,
				   AT_SYMLINK_NOFOLLOW, 0);
		if (rv != TAWC_ENOENT) return rv;
	}
	if (!priv)
		return TAWC_RAW(TAWC_SYS_fchownat, t.fd, (long)t.path,
				args->c, args->d, sflags, 0);
	long rv = TAWC_RAW(TAWC_SYS_fstatat, t.fd, (long)t.path,
			   (long)&probe, sflags, 0, 0);
	return rv < 0 ? rv : 0;
}

/* AT_SYMLINK_NOFOLLOW drives translation too, or pacman's symlink
 * extraction would set times on the (missing) target. */
static long handle_utimensat(const tawcroot_syscall_args *args,
			     ucontext_t *uc)
{
	(void)uc;
	int dirfd = (int)args->a;
	const char *gpath = (const char *)(uintptr_t)args->b;
	int flags = (int)args->d;
	/* NULL path (futimens) or AT_EMPTY_PATH: the fd itself, which may
	 * be an O_PATH fd, or the cwd for AT_FDCWD. Our own "" goes to the
	 * kernel, never the guest's pointer a sibling thread could
	 * rewrite. */
	if (!gpath || (flags & AT_EMPTY_PATH)) {
		long empty = tawcroot_fs_path_is_empty(gpath);
		if (empty < 0) return empty;
		if (empty) {
			if (tawcroot_fd_is_reserved(dirfd)) return TAWC_EBADF;
			if (tawcroot_fs_fd_in_ro_bind(dirfd, 0))
				return TAWC_EROFS;
			long rv = TAWC_RAW(TAWC_SYS_utimensat, dirfd,
					   gpath ? (long)"" : 0, args->c,
					   flags, 0, 0);
			if (rv != TAWC_EINVAL || !gpath) return rv;
			/* Pre-5.8 kernels: no AT_EMPTY_PATH here. */
			if (dirfd == AT_FDCWD)
				return TAWC_RAW(TAWC_SYS_utimensat, AT_FDCWD,
						(long)".", args->c, 0, 0, 0);
			TAWCROOT_PATH_SCRATCH_AUTO(ps);
			long e = tawcroot_fs_proc_path(ps, dirfd, NULL);
			if (e) return e;
			return TAWC_RAW(TAWC_SYS_utimensat, AT_FDCWD,
					(long)ps->buf[2], args->c, 0, 0, 0);
		}
	}
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, dirfd, gpath,
					  follow_mode(flags & AT_SYMLINK_NOFOLLOW),
					  TAWCROOT_PATH_INTENT_WRITE, &t);
	if (e) return e;
	/* NOFOLLOW times on an emulated name land on the shared object. */
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if ((flags & AT_SYMLINK_NOFOLLOW) &&
	    tawcroot_fs_emulated_leaf(&t, tok)) {
		long rv = TAWC_RAW(TAWC_SYS_utimensat, tawcroot_store_link_fd,
				   (long)tok, args->c, flags, 0, 0);
		if (rv != TAWC_ENOENT) return rv;
	}
	return TAWC_RAW(TAWC_SYS_utimensat, t.fd, (long)tawcroot_fs_arg(&t),
			args->c, flags, 0, 0);
}

/* ---- calls with no *at form: /proc/self/fd/<fd>/<suffix> ------------ */

/* Untrapped, GLib/GIO monitors would watch host paths. */
static long handle_inotify_add_watch(const tawcroot_syscall_args *args,
				     ucontext_t *uc)
{
	(void)uc;
	unsigned int mask = (unsigned int)args->c;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, AT_FDCWD,
					  (const char *)(uintptr_t)args->b,
					  follow_mode(mask & 0x02000000U
						      /*IN_DONT_FOLLOW*/),
					  TAWCROOT_PATH_INTENT_READ, &t);
	if (!e) e = tawcroot_fs_proc_path(scratch, t.fd, tawcroot_fs_arg(&t));
	if (e) return e;
	return TAWC_RAW(TAWC_SYS_inotify_add_watch, args->a,
			(long)scratch->buf[2], mask, 0, 0, 0);
}

/* Never open+ftruncate: opening a FIFO blocks and a device open has side
 * effects; the kernel answers both EINVAL without opening. */
static long handle_truncate(const tawcroot_syscall_args *args,
			    ucontext_t *uc)
{
	(void)uc;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, AT_FDCWD,
					  (const char *)(uintptr_t)args->a,
					  TAWCROOT_PATH_FOLLOW,
					  TAWCROOT_PATH_INTENT_WRITE, &t);
	if (!e) e = tawcroot_fs_proc_path(scratch, t.fd, tawcroot_fs_arg(&t));
	if (e) return e;
	return TAWC_RAW(TAWC_SYS_truncate, (long)scratch->buf[2], args->b,
			0, 0, 0, 0);
}

/* LP64 kernel struct statfs (identical on aarch64 and x86_64). Not
 * fstatfs on an O_PATH fd: Android 5.4 kernels EBADF that. */
struct tawc_statfs64 {
	long f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
	int  f_fsid[2];
	long f_namelen, f_frsize, f_flags, f_spare[4];
};
#define TAWC_ST_RDONLY 0x0001

/* An RO route reports ST_RDONLY (df, pacman's space check). */
static long handle_statfs(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	void *out = (void *)(uintptr_t)args->b;
	if (!out) return TAWC_EFAULT;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	long e = tawcroot_fs_fetch_path(scratch, 0,
					(const char *)(uintptr_t)args->a);
	if (e) return e;
	struct tawc_statfs64 local;
	/* /dev/shm is the memfd mount: its numbers come from a probe
	 * memfd (Python's multiprocessing heap checks free space). */
	const char *shm_name;
	int kind = tawcroot_fs_classify_shm(scratch->buf[0], &shm_name);
	if (kind != SHM_PEEK_NONE) {
		if (kind == SHM_PEEK_NAME) {
			long a = tawcroot_shm_access_name(shm_name);
			if (a < 0) return a;
		}
		long pfd = tawc_memfd_create("tawcroot-statfs-probe",
					     MFD_CLOEXEC);
		if (pfd < 0) return pfd;
		long rv = TAWC_RAW(TAWC_SYS_fstatfs, pfd, (long)&local, 0, 0,
				   0, 0);
		tawc_close((int)pfd);
		if (rv != 0) return rv;
		long ce = tawc_copy_to_guest(out, &local, sizeof local);
		return ce < 0 ? ce : 0;
	}
	struct fs_path t;
	e = tawcroot_fs_translate_local(scratch, 0, AT_FDCWD,
					TAWCROOT_PATH_FOLLOW,
					TAWCROOT_PATH_INTENT_READ, &t);
	if (!e) e = tawcroot_fs_proc_path(scratch, t.fd, tawcroot_fs_arg(&t));
	if (e) return e;
	long rv = TAWC_RAW(TAWC_SYS_statfs, (long)scratch->buf[2],
			   (long)&local, 0, 0, 0, 0);
	if (rv != 0) return rv;
	if (t.ro) local.f_flags |= TAWC_ST_RDONLY;
	long ce = tawc_copy_to_guest(out, &local, sizeof local);
	return ce < 0 ? ce : 0;
}

void tawcroot_fs_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_openat,      handle_openat);
	tawcroot_handoff_register_post(TAWC_HANDOFF_POST_OPEN, open_post);
	tawcroot_dispatch_install(TAWC_SYS_readlinkat,  handle_readlinkat);
	/* ENOSYS sends every caller back to the *at calls we translate;
	 * untrapped they would resolve against the host. */
	tawcroot_dispatch_install(TAWC_SYS_openat2,     tawcroot_deny_enosys);
	tawcroot_dispatch_install(TAWC_SYS_fchmodat2,   tawcroot_deny_enosys);
	tawcroot_dispatch_install(TAWC_SYS_inotify_add_watch,
				  handle_inotify_add_watch);
	/* faccessat2 is answered through faccessat: Android traps NR 439. */
	tawcroot_dispatch_install(TAWC_SYS_faccessat,   handle_faccessat);
	tawcroot_dispatch_install(TAWC_SYS_faccessat2,  handle_faccessat);
	tawcroot_dispatch_install(TAWC_SYS_chdir,       handle_chdir);
	tawcroot_dispatch_install(TAWC_SYS_getcwd,      handle_getcwd);
	tawcroot_dispatch_install(TAWC_SYS_mkdirat,     handle_mkdirat);
	tawcroot_dispatch_install(TAWC_SYS_fchmodat,    handle_fchmodat);
	tawcroot_dispatch_install(TAWC_SYS_fchmod,      handle_fchmod);
	tawcroot_dispatch_install(TAWC_SYS_fchown,      handle_fchown);
	tawcroot_dispatch_install(TAWC_SYS_fchownat,    handle_fchownat);
	tawcroot_dispatch_install(TAWC_SYS_utimensat,   handle_utimensat);
	tawcroot_dispatch_install(TAWC_SYS_truncate,    handle_truncate);
	tawcroot_dispatch_install(TAWC_SYS_mknodat,     handle_mknodat);
	tawcroot_dispatch_install(TAWC_SYS_statfs,      handle_statfs);

	tawcroot_fs_stat_register();
	tawcroot_fs_link_register();
	tawcroot_fs_xattr_register();
#if defined(__x86_64__)
	tawcroot_legacy_x86_register();
#endif
}
