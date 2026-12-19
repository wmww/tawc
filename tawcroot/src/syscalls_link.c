/* Name creation and removal — linkat, renameat, unlinkat, symlinkat —
 * and with them the hardlink-emulation front end
 * (notes/tawcroot/link-emulation.md); the store is linkstore.c. */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "linkstore.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "shm.h"
#include "syscalls_fs.h"
#include "syscalls_fs_internal.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"
#include "usercopy.h"

/* v1 link emulation, for when the store can't be used (none configured
 * or creatable, cross-fs bind source, a name in a bind): move the file
 * to the NEW name (NOREPLACE keeps link()'s EEXIST) and leave a
 * guest-absolute symlink at the old one. That direction keeps the data
 * at the final name of the link(tmp, final) + unlink(tmp) publish idiom
 * (git). `orig_rv` is reported when the fallback can't proceed. */
static long link_fallback_v1(int src_fd, const char *src_suf,
			     int dst_fd, const char *dst_suf, long orig_rv)
{
	long re = TAWC_RAW(TAWC_SYS_renameat2, src_fd, (long)src_suf,
			   dst_fd, (long)dst_suf, RENAME_NOREPLACE, 0);
	if (re == TAWC_EEXIST || re == TAWC_EXDEV) return re;
	if (re) return orig_rv;
	/* The target is the destination's guest path, reverse-translated
	 * from its host path ("/" + suffix is wrong under a bind). */
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *host       = scratch->buf[0];
	char *abs_target = scratch->buf[1];
	long hn = tawcroot_proc_fd_to_host_path(dst_fd, host,
						TAWCROOT_PATH_SCRATCH_SIZE);
	size_t pos = (size_t)hn;
	if (hn > 0 &&
	    !tawc_str_append(host, TAWCROOT_PATH_SCRATCH_SIZE, &pos, "/") &&
	    !tawc_str_append(host, TAWCROOT_PATH_SCRATCH_SIZE, &pos, dst_suf) &&
	    tawcroot_host_path_to_guest_abs(host, pos, abs_target,
					    TAWCROOT_PATH_SCRATCH_SIZE) > 0 &&
	    TAWC_RAW(TAWC_SYS_symlinkat, (long)abs_target, src_fd,
		     (long)src_suf, 0, 0, 0) == 0)
		return 0;
	/* Roll back so a failed link leaves the tree unchanged. */
	TAWC_RAW(TAWC_SYS_renameat2, dst_fd, (long)dst_suf,
		 src_fd, (long)src_suf, 0, 0);
	return orig_rv;
}

/* On a bind src (reserved, but neither the rootfs nor the store)?
 * Emulated names are never planted there: binds skip the resolver, so a
 * token symlink would be unresolvable on FOLLOW opens. Guest-dirfd
 * passthroughs aren't reserved and count as not in a bind. */
static int fs_path_in_bind(const struct fs_path *t)
{
	return t->fd != tawcroot_view_rootfs_fd() &&
	       t->fd != tawcroot_store_link_fd &&
	       tawcroot_fd_is_reserved(t->fd);
}

/* ADD a name to cluster `tok`. A DEGRADED store refuses (raw EPERM);
 * a bind destination is EXDEV (tools fall back to copy). */
static long link_add(const char *tok, const struct fs_path *tnew,
		     const char *npath)
{
	if (tawcroot_linkstore_state() != TAWCROOT_STORE_READY)
		return TAWC_EPERM;
	if (fs_path_in_bind(tnew)) return TAWC_EXDEV;
	return tawcroot_link_add(tok, tnew->fd, npath);
}

/* A source already inside the store, judged by host path: an object
 * ADDs (NEW would rename it out of link/, dangling its cluster), a
 * linkable O_TMPFILE publishes. 1 and *rv when handled. */
static int link_store_source(const char *hostp, const struct fs_path *tnew,
			     const char *npath, long *rv)
{
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if (tawcroot_link_host_path_token(hostp, tok, sizeof tok))
		*rv = link_add(tok, tnew, npath);
	else if (tawcroot_link_host_path_tmp(hostp, tok, sizeof tok))
		*rv = tawcroot_link_publish_tmp(tok, tnew->fd, npath);
	else
		return 0;
	return 1;
}

/* After the host linkat was refused: NEW where the store allows it,
 * else v1. A DEGRADED store (newer format) gets the raw error and no
 * writes; EXDEV (cross-fs source) and EPERM (no store) from NEW fall
 * back to v1. */
static long link_emulate(int sfd, const char *ssuf, int in_bind,
			 const struct fs_path *tnew, const char *npath,
			 long host_rv)
{
	if (in_bind || fs_path_in_bind(tnew))
		return link_fallback_v1(sfd, ssuf, tnew->fd, npath, host_rv);
	int st = tawcroot_linkstore_state();
	if (st == TAWCROOT_STORE_READY || st == TAWCROOT_STORE_LATENT) {
		long nrv = tawcroot_link_new(sfd, ssuf, tnew->fd, npath);
		if (nrv != TAWC_EXDEV && nrv != TAWC_EPERM) return nrv;
		st = tawcroot_linkstore_state();
	}
	if (st == TAWCROOT_STORE_DEGRADED) return host_rv;
	return link_fallback_v1(sfd, ssuf, tnew->fd, npath, host_rv);
}

/* AT_EMPTY_PATH source: the file `olddirfd` refers to, found through
 * its /proc link (which tracks renames). Store residents are detected
 * before the host attempt; the unprivileged kernel refuses this linkat
 * with ENOENT (CAP_DAC_READ_SEARCH), so ENOENT engages emulation too.
 * Nameless sources (memfd, O_EXCL tmpfile, unlinked) are EXDEV. */
static long linkat_empty_path(struct tawcroot_path_scratch *scratch,
			      int olddirfd, int newdirfd,
			      const char *newpath, int flags)
{
	if (tawcroot_fd_is_reserved(olddirfd)) return TAWC_EBADF;
	struct fs_path tnew;
	long e = tawcroot_fs_translate_at(scratch, 0, newdirfd, newpath,
					  TAWCROOT_PATH_PARENT_CREATE,
					  TAWCROOT_PATH_INTENT_WRITE, &tnew);
	if (e) return e;
	const char *npath = tawcroot_fs_arg(&tnew);
	/* The store-path compares need an open store. */
	(void)tawcroot_linkstore_latent_upgrade();

	char *hostp = scratch->buf[2];
	long hn = tawcroot_proc_fd_to_host_path(olddirfd, hostp,
						TAWCROOT_PATH_SCRATCH_SIZE);
	if (hn <= 0) hostp[0] = 0;
	/* RO-bind source: a same-fs host link would hand out a writable
	 * name for read-only content. EXDEV, like the path form. */
	if (hn > 0 && tawcroot_host_path_in_ro_bind(hostp, (size_t)hn))
		return TAWC_EXDEV;
	long rv;
	if (link_store_source(hostp, &tnew, npath, &rv)) return rv;

	rv = TAWC_RAW(TAWC_SYS_linkat, olddirfd, (long)"", tnew.fd,
		      (long)npath, flags, 0);
	if (rv != TAWC_EACCES && rv != TAWC_EPERM && rv != TAWC_ENOENT)
		return rv;
	struct stat st;
	if (TAWC_RAW(TAWC_SYS_fstat, olddirfd, (long)&st, 0, 0, 0, 0) != 0 ||
	    S_ISDIR(st.st_mode))
		return rv;
	if (st.st_nlink == 0 || hostp[0] != '/') return TAWC_EXDEV;
	/* The /proc link is best-effort: it must still name this inode (a
	 * racing rename, " (deleted)") and lie in the view — NEW must not
	 * move an arbitrary host file into the store. */
	struct stat pst;
	char *gview = scratch->buf[3];
	if (TAWC_RAW(TAWC_SYS_fstatat, AT_FDCWD, (long)hostp, (long)&pst,
		     AT_SYMLINK_NOFOLLOW, 0, 0) != 0 ||
	    pst.st_dev != st.st_dev || pst.st_ino != st.st_ino ||
	    tawcroot_host_path_to_guest_abs(hostp, (size_t)hn, gview,
					    TAWCROOT_PATH_SCRATCH_SIZE) <= 0)
		return TAWC_EXDEV;
	/* In view but not under the rootfs: a bind. */
	int src_in_bind = !tawcroot_host_path_under_rootfs(hostp, (size_t)hn);
	return link_emulate(AT_FDCWD, hostp, src_in_bind, &tnew, npath, rv);
}

/* link/rename between /dev/shm names are the IPC broker's (shm.h);
 * between a name and anything else, EXDEV, as across filesystems.
 * Returns 1 with *rv set when handled. */
static int shm_two(const struct fs_path *told, const struct fs_path *tnew,
		   int rename, unsigned int rflags, long *rv)
{
	const char *on, *nn;
	int ok = tawcroot_fs_classify_shm(told, &on);
	int nk = tawcroot_fs_classify_shm(tnew, &nn);
	if (ok == SHM_PEEK_NONE && nk == SHM_PEEK_NONE) return 0;
	if (ok == SHM_PEEK_NAME && nk == SHM_PEEK_DIR)
		*rv = rename ? TAWC_EISDIR : TAWC_EEXIST;
	else if (ok != SHM_PEEK_NAME || nk != SHM_PEEK_NAME)
		*rv = TAWC_EXDEV;
	else if (rflags & ~(unsigned int)(RENAME_NOREPLACE | RENAME_EXCHANGE))
		*rv = TAWC_EINVAL;
	else if ((rflags & RENAME_NOREPLACE) && (rflags & RENAME_EXCHANGE))
		*rv = TAWC_EINVAL;
	else
		*rv = tawcroot_shm_link(on, nn, rename, (int)rflags);
	return 1;
}

/* Order matters (link-emulation.md "linkat source detection"): an
 * emulated-name or store-resident source is detected BEFORE the host
 * attempt — a host link of the token symlink (lnk_file may be allowed)
 * or of an object fd would be an uncounted referrer. Only then the
 * host linkat; EACCES/EPERM engage emulation, except for a directory
 * source (the kernel's own EPERM). */
static long handle_linkat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	const char *oldpath = (const char *)(uintptr_t)args->b;
	int flags = (int)args->e;
	int follow = flags & 0x400 /*AT_SYMLINK_FOLLOW*/;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);

	if (flags & AT_EMPTY_PATH) {
		long empty = tawcroot_fs_path_is_empty(oldpath);
		if (empty < 0) return empty;
		if (empty)
			return linkat_empty_path(scratch, (int)args->a,
						 (int)args->c,
						 (const char *)(uintptr_t)args->d,
						 flags);
	}

	if (flags & ~(0x400 /*AT_SYMLINK_FOLLOW*/ | AT_EMPTY_PATH))
		return TAWC_EINVAL;
	/* The source translates as a read so told.ro is learnt; refusing
	 * it is the EXDEV below. */
	struct fs_path told, tnew;
	long e = tawcroot_fs_translate_at(scratch, 0, (int)args->a, oldpath,
					  follow ? TAWCROOT_PATH_FOLLOW
						 : TAWCROOT_PATH_NOFOLLOW,
					  TAWCROOT_PATH_INTENT_READ, &told);
	if (!e) e = tawcroot_fs_translate_at(scratch, 2, (int)args->c,
					     (const char *)(uintptr_t)args->d,
					     TAWCROOT_PATH_PARENT_CREATE,
					     TAWCROOT_PATH_INTENT_WRITE,
					     &tnew);
	if (e) return e;
	long rv;
	if (shm_two(&told, &tnew, 0, 0, &rv)) return rv;
	/* Root operands go to the kernel as "." (EPERM / EEXIST). */
	const char *opath = tawcroot_fs_arg(&told);
	const char *npath = tawcroot_fs_arg(&tnew);

	/* RO-bind source: EXDEV even for a same-fs bind, where the host
	 * link would succeed with writable content — a deliberate
	 * divergence (path-translation.md "Read-only binds"). */
	if (told.ro) return TAWC_EXDEV;

	/* Token sources, detected before the host attempt. A process
	 * started before the store existed opens it on the way (the walk
	 * and emulated_leaf upgrade), or a token name would be linked as a
	 * plain symlink. */
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if (told.fd == tawcroot_store_link_fd && told.fd >= 0) {
		/* The resolver followed a token; a residual '/' used it
		 * as a directory. */
		for (const char *q = told.path; *q; q++)
			if (*q == '/') return TAWC_ENOTDIR;
		return link_add(told.path, &tnew, npath);
	}
	if (!follow && tawcroot_fs_emulated_leaf(&told, tok))
		return link_add(tok, &tnew, npath);
	if (follow && tawcroot_linkstore_latent_upgrade() >= 0) {
		/* Spellings the resolver never sees (/proc/self/fd/N goes
		 * through the /proc bind) can still reach the store: open
		 * the source and check its host path. */
		long pfd = tawc_openat(told.fd, opath, O_PATH | O_CLOEXEC, 0);
		if (pfd >= 0) {
			char *hostp = scratch->buf[0];
			long hn = tawcroot_proc_fd_to_host_path(
				(int)pfd, hostp, TAWCROOT_PATH_SCRATCH_SIZE);
			tawc_close((int)pfd);
			if (hn > 0 && link_store_source(hostp, &tnew, npath, &rv))
				return rv;
		}
	}

	rv = TAWC_RAW(TAWC_SYS_linkat, told.fd, (long)opath,
			   tnew.fd, (long)npath, flags, 0);
	if (rv != TAWC_EACCES && rv != TAWC_EPERM) return rv;
	/* Emulating a directory "link" would rename it away. */
	struct stat st;
	if (TAWC_RAW(TAWC_SYS_fstatat, told.fd, (long)opath, (long)&st,
		     AT_SYMLINK_NOFOLLOW, 0, 0) != 0 || S_ISDIR(st.st_mode))
		return rv;
	/* A NOFOLLOW symlink source becomes a symlink object, which the
	 * resolver splices back into the walk (readlink_store). */
	return link_emulate(told.fd, opath, fs_path_in_bind(&told), &tnew,
			    npath, rv);
}

/* unlink of an emulated name is a counted DEL. AT_REMOVEDIR passes
 * through: the kernel ENOTDIRs a symlink leaf itself. */
static long handle_unlinkat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int dirfd = (int)args->a;
	int flag = (int)args->c;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	long e = tawcroot_fs_fetch_path(scratch, 0,
					(const char *)(uintptr_t)args->b);
	if (e) return e;

	struct fs_path t;
	e = tawcroot_fs_translate_local(scratch, 0, dirfd,
					TAWCROOT_PATH_PARENT_REMOVE,
					TAWCROOT_PATH_INTENT_WRITE, &t);
	if (e) return e;
	const char *shm_name;
	int kind = tawcroot_fs_classify_shm(&t, &shm_name);
	if (kind == SHM_PEEK_NAME)
		return (flag & AT_REMOVEDIR) ? TAWC_ENOTDIR
					     : tawcroot_shm_unlink(shm_name);
	if (kind == SHM_PEEK_DIR)
		return (flag & AT_REMOVEDIR) ? TAWC_EBUSY : TAWC_EISDIR;
	/* The kernel's errnos for "/" (rmdir(".") would be EINVAL). */
	if (t.is_root)
		return (flag & AT_REMOVEDIR) ? TAWC_EBUSY : TAWC_EISDIR;
	char tok[TAWCROOT_LINK_TOKEN_MAX];
	if (!(flag & AT_REMOVEDIR) && tawcroot_fs_emulated_leaf(&t, tok))
		return tawcroot_link_del(tok, t.fd, t.path);
	long rv = TAWC_RAW(TAWC_SYS_unlinkat, t.fd, (long)t.path, flag,
			   0, 0, 0);
	/* `..` reaches the kernel as "<dir>/.", which is EINVAL here. */
	if (rv == TAWC_EINVAL && (flag & AT_REMOVEDIR)) {
		const char *p = scratch->buf[0];
		size_t n = tawc_strlen(p);
		while (n > 0 && p[n - 1] == '/') n--;
		if (n >= 2 && p[n - 1] == '.' && p[n - 2] == '.')
			return TAWC_ENOTEMPTY;
	}
	return rv;
}

/* Only the destination is a path. Forgery guard: a guest-authored
 * `tawcroot:` target would be a phantom referrer of a cluster, the one
 * route to data loss; refused even with no store open, since such a
 * target would go live once one is. */
static long handle_symlinkat(const tawcroot_syscall_args *args,
			     ucontext_t *uc)
{
	(void)uc;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *tgt = scratch->buf[2];
	long tn = tawc_copy_string_from_guest(tgt, TAWCROOT_PATH_SCRATCH_SIZE,
					      (const char *)(uintptr_t)args->a);
	if (tn < 0) return tn;
	if (tn >= TAWCROOT_LINK_GUARD_PREFIX_LEN &&
	    memcmp(tgt, TAWCROOT_LINK_GUARD_PREFIX,
		   TAWCROOT_LINK_GUARD_PREFIX_LEN) == 0)
		return TAWC_EPERM;
	struct fs_path t;
	long e = tawcroot_fs_translate_at(scratch, 0, (int)args->b,
					  (const char *)(uintptr_t)args->c,
					  TAWCROOT_PATH_PARENT_CREATE,
					  TAWCROOT_PATH_INTENT_WRITE, &t);
	if (e) return e;
	return TAWC_RAW(TAWC_SYS_symlinkat, (long)tgt, t.fd,
			(long)tawcroot_fs_arg(&t), 0, 0, 0);
}

/* renameat and renameat2 share this; renameat is flags 0. Both operands
 * are write intents, so an RO bind EROFSes before anything else. */
static long do_renameat(int olddirfd, const char *oldpath,
			int newdirfd, const char *newpath,
			unsigned int rflags)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path told, tnew;
	long e = tawcroot_fs_translate_at(scratch, 0, olddirfd, oldpath,
					  TAWCROOT_PATH_PARENT_REMOVE,
					  TAWCROOT_PATH_INTENT_WRITE, &told);
	if (!e) e = tawcroot_fs_translate_at(scratch, 2, newdirfd, newpath,
					     TAWCROOT_PATH_PARENT_CREATE,
					     TAWCROOT_PATH_INTENT_WRITE,
					     &tnew);
	if (e) return e;
	long rv;
	if (shm_two(&told, &tnew, 1, rflags, &rv)) return rv;
	/* Root operands go to the kernel as "." (EBUSY / EEXIST). */
	const char *opath = tawcroot_fs_arg(&told);
	const char *npath = tawcroot_fs_arg(&tnew);

	/* Plain replace of an emulated name: two names of one cluster is
	 * POSIX's same-inode no-op; otherwise CLOBBER (rename under the
	 * store lock, then decrement). NOREPLACE gets the kernel's EEXIST
	 * off the symlink, EXCHANGE swaps entries without count change, and
	 * opaque targets make moving a name free. */
	char ntok[TAWCROOT_LINK_TOKEN_MAX], otok[TAWCROOT_LINK_TOKEN_MAX];
	if (!(rflags & (RENAME_NOREPLACE | RENAME_EXCHANGE)) &&
	    tawcroot_fs_emulated_leaf(&tnew, ntok)) {
		if (tawcroot_fs_emulated_leaf(&told, otok) &&
		    tawc_streq(otok, ntok))
			return 0;
		return tawcroot_link_clobber(told.fd, opath,
					     tnew.fd, npath, rflags);
	}
	return TAWC_RAW(TAWC_SYS_renameat2, told.fd, (long)opath,
			tnew.fd, (long)npath, rflags, 0);
}

static long handle_renameat2(const tawcroot_syscall_args *args,
			     ucontext_t *uc)
{
	(void)uc;
	return do_renameat((int)args->a, (const char *)(uintptr_t)args->b,
			   (int)args->c, (const char *)(uintptr_t)args->d,
			   (unsigned int)args->e);
}

static long handle_renameat(const tawcroot_syscall_args *args,
			    ucontext_t *uc)
{
	(void)uc;
	return do_renameat((int)args->a, (const char *)(uintptr_t)args->b,
			   (int)args->c, (const char *)(uintptr_t)args->d, 0);
}

void tawcroot_fs_link_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_linkat,      handle_linkat);
	tawcroot_dispatch_install(TAWC_SYS_renameat,    handle_renameat);
	tawcroot_dispatch_install(TAWC_SYS_renameat2,   handle_renameat2);
	tawcroot_dispatch_install(TAWC_SYS_unlinkat,    handle_unlinkat);
	tawcroot_dispatch_install(TAWC_SYS_symlinkat,   handle_symlinkat);
}
