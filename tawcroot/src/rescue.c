/* See include/rescue.h.
 *
 * Async-signal-safe: raw syscalls, fixed storage, no allocation. The
 * only shared state is the slot table, whose ownership word is claimed
 * with a CAS and otherwise written by the owning thread alone.
 *
 * A slot is held only while its thread re-runs a handler that came
 * back EACCES, so nothing leaks when a handler never returns: exit(2)
 * never fails that way, and exec releases first
 * (tawcroot_rescue_restore). A fork from a multi-threaded guest can
 * still copy a sibling's in-flight slot into the child; bounded, and
 * reclaimed on tid reuse. A rename's pins are copied with it and stay
 * open in the child until it execs.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/stat.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "identity.h"
#include "io.h"
#include "path.h"
#include "raw_sys.h"
#include "rescue.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

/* Threads rescuing at the same moment. Beyond this the guest sees the
 * original EACCES. */
#define RESCUE_SLOTS       16
/* Widen-and-rerun rounds per call. Each can open one more unsearchable
 * directory on the way (the walk stops at the first one). */
#define RESCUE_PASSES       4
/* linkat/renameat translate two paths per run; nothing translates
 * more. Duplicates are not recorded twice. */
#define RESCUE_MAX_ROUTES  (2 * (RESCUE_PASSES + 1))
/* Routes longer than this are not rescued. Distro paths sit far below
 * it; the cap is what keeps the table out of megabyte territory. */
#define RESCUE_PATH_MAX  1024
/* Widened inodes per call: path components across both routes, plus
 * their base fds. */
#define RESCUE_MAX_SAVED   40

struct rescue_route {
	int    base_fd;
	size_t len;
	char   path[RESCUE_PATH_MAX];
};

/* One widened inode, addressed the way we found it: a prefix of a
 * recorded route. `prefix_len` 0 means the route's base fd itself.
 * A rename can move the inode, or a link its path runs through, so
 * there an O_PATH fd (`pin`) holds it instead. */
struct rescue_saved {
	unsigned short route;
	unsigned short prefix_len;
	unsigned int   mode;        /* the mode bits to put back */
	int            pin;         /* -1: by path */
	unsigned long  dev, ino;
};

struct rescue_slot {
	int n_routes;
	int n_saved;
	int overflow;   /* something didn't fit — do not rescue this call */
	struct rescue_route routes[RESCUE_MAX_ROUTES];
	struct rescue_saved saved[RESCUE_MAX_SAVED];
};

/* Ownership words live apart from the payload so the lookup scan walks
 * a handful of cache lines instead of one per slot. 0 = free. */
static long               g_slot_tid[RESCUE_SLOTS];
static struct rescue_slot g_slots[RESCUE_SLOTS];
static int                g_claimed;   /* fast "nobody is rescuing" gate */

static long current_tid(void)
{
	long t = TAWC_RAW(TAWC_SYS_gettid, 0, 0, 0, 0, 0, 0);
	return t > 0 ? t : 0;
}

static int slot_claim(long tid)
{
	if (tid == 0) return -1;
	for (int i = 0; i < RESCUE_SLOTS; i++) {
		/* Reclaim our own stale slot first (a tid whose previous
		 * owner died without returning to the wrapper), then take
		 * a free one. */
		long expected = __atomic_load_n(&g_slot_tid[i], __ATOMIC_ACQUIRE);
		if (expected != tid) {
			expected = 0;
			if (!__atomic_compare_exchange_n(&g_slot_tid[i],
							 &expected, tid, 0,
							 __ATOMIC_ACQUIRE,
							 __ATOMIC_RELAXED))
				continue;
			__atomic_fetch_add(&g_claimed, 1, __ATOMIC_RELAXED);
		}
		g_slots[i].n_routes = 0;
		g_slots[i].n_saved  = 0;
		g_slots[i].overflow = 0;
		return i;
	}
	return -1;
}

/* Free `idx` if `tid` still owns it. Freeing the slot before dropping
 * the count keeps g_claimed from flashing to 0 while another thread
 * still holds one, which would make its slot_find() drop routes. */
static void slot_release(int idx, long tid)
{
	long expected = tid;
	if (__atomic_compare_exchange_n(&g_slot_tid[idx], &expected, 0, 0,
					__ATOMIC_RELEASE, __ATOMIC_RELAXED))
		__atomic_fetch_sub(&g_claimed, 1, __ATOMIC_RELAXED);
}

static int slot_owned(int idx, long tid)
{
	return __atomic_load_n(&g_slot_tid[idx], __ATOMIC_ACQUIRE) == tid;
}

/* The calling thread's slot, or -1. */
static int slot_find(void)
{
	if (__atomic_load_n(&g_claimed, __ATOMIC_RELAXED) == 0) return -1;
	long tid = current_tid();
	if (tid == 0) return -1;
	for (int i = 0; i < RESCUE_SLOTS; i++)
		if (slot_owned(i, tid)) return i;
	return -1;
}

void tawcroot_rescue_note(int base_fd, const char *path)
{
	int idx = slot_find();
	if (idx < 0 || !path) return;
	struct rescue_slot *s = &g_slots[idx];
	if (s->overflow) return;

	size_t n = 0;
	while (path[n] && n < RESCUE_PATH_MAX - 1) n++;
	if (path[n]) { s->overflow = 1; return; }
	for (int i = 0; i < s->n_routes; i++)
		if (s->routes[i].base_fd == base_fd && s->routes[i].len == n &&
		    memcmp(s->routes[i].path, path, n) == 0)
			return;
	if (s->n_routes >= RESCUE_MAX_ROUTES) { s->overflow = 1; return; }

	struct rescue_route *r = &s->routes[s->n_routes++];
	memcpy(r->path, path, n);
	r->path[n]  = 0;
	r->len      = n;
	r->base_fd  = base_fd;
}

/* What a syscall needs of the LEAF's own permissions. */
enum rescue_leaf {
	/* Nothing, only search/write on its parent (unlink, mkdir,
	 * mknod, symlink, link, the stat family): widening it is wasted
	 * work. */
	RESCUE_LEAF_NONE,
	/* Access to the inode itself. Never a reason to add x:
	 * CAP_DAC_OVERRIDE does not grant exec on a file with no execute
	 * bit either, and faccessat(X_OK) must stay honest. We only ever
	 * add u+rw to a regular leaf (directories get u+rwx wherever they
	 * appear — a directory's x IS its search bit). */
	RESCUE_LEAF_ACCESS,
	/* rename: a directory changing parents needs write on itself,
	 * for its `..`; other leaves need nothing. Both operands move
	 * under RENAME_EXCHANGE. Widened inodes are pinned. */
	RESCUE_LEAF_MOVE,
};

static enum rescue_leaf rescue_needs_leaf(long nr)
{
	switch (nr) {
	case TAWC_SYS_openat:
	case TAWC_SYS_truncate:
	case TAWC_SYS_faccessat:
	case TAWC_SYS_faccessat2:
	case TAWC_SYS_chdir:
	case TAWC_SYS_chroot:
	case TAWC_SYS_execve:
	case TAWC_SYS_execveat:
	case TAWC_SYS_utimensat:
	case TAWC_SYS_setxattr:
	case TAWC_SYS_lsetxattr:
	case TAWC_SYS_getxattr:
	case TAWC_SYS_lgetxattr:
	case TAWC_SYS_listxattr:
	case TAWC_SYS_llistxattr:
	case TAWC_SYS_removexattr:
	case TAWC_SYS_lremovexattr:
	case TAWC_SYS_inotify_add_watch:
#if defined(__x86_64__)
	case TAWC_SYS_open:
	case TAWC_SYS_creat:
	case TAWC_SYS_access:
	case TAWC_SYS_utime:
	case TAWC_SYS_utimes:
	case TAWC_SYS_futimesat:
#endif
		return RESCUE_LEAF_ACCESS;
	case TAWC_SYS_renameat:
	case TAWC_SYS_renameat2:
#if defined(__x86_64__)
	case TAWC_SYS_rename:
#endif
		return RESCUE_LEAF_MOVE;
	default:
		return RESCUE_LEAF_NONE;
	}
}

/* chmod the inode `pin` holds, or without one (-1) `path` relative to
 * `fd`; a NULL path is `fd` itself. fchmod refuses O_PATH fds, and "."
 * needs the directory's own search bit; the /proc link needs neither. */
static long chmod_inode(int pin, int fd, const char *path,
			 unsigned int mode)
{
	char link[40];
	if (!path) pin = fd;
	if (pin >= 0) {
		long n = tawc_proc_fd_path(link, sizeof link, pin, NULL);
		if (n < 0) return n;
		fd   = AT_FDCWD;
		path = link;
	}
	return TAWC_RAW(TAWC_SYS_fchmodat, fd, (long)path, mode, 0, 0, 0);
}

/* Widen one inode reached as `path` relative to `fd` (NULL: `fd`
 * itself, which holds the inode without a pin). Returns 1 when
 * the inode is owned by the app uid (whether or not anything needed
 * widening) — that is what licenses the retry.
 *
 * Never chmods through a symlink: leaves are symlinks under the
 * NOFOLLOW ops and every emulated hardlink name is a
 * `tawcroot:link:<token>` symlink, while fchmodat has no
 * AT_SYMLINK_NOFOLLOW. So we stat NOFOLLOW and leave symlinks alone. */
static int widen_one(struct rescue_slot *s, int ri, size_t prefix_len,
		     int fd, const char *path, unsigned int uid,
		     enum rescue_leaf leaf, int is_leaf)
{
	int pin = -1;
	if (leaf == RESCUE_LEAF_MOVE && path) {
		long p = tawc_openat(fd, path,
				     O_PATH | O_NOFOLLOW | O_CLOEXEC, 0);
		/* A moved leaf can't be restored by path. The rest falls
		 * back to it. */
		if (p < 0 && is_leaf) return 0;
		if (p >= 0) pin = (int)p;
	}

	struct stat st;
	int found = 0;
	long sr = pin >= 0 || !path
		? TAWC_RAW(TAWC_SYS_fstat, path ? pin : fd, (long)&st,
			   0, 0, 0, 0)
		: TAWC_RAW(TAWC_SYS_fstatat, fd, (long)path, (long)&st,
			   AT_SYMLINK_NOFOLLOW, 0, 0);
	if (sr < 0 || (unsigned int)st.st_uid != uid) goto out;
	found = 1;

	unsigned int mode = st.st_mode & 07777u;
	unsigned int want = mode;
	if (S_ISDIR(st.st_mode))
		want |= S_IRUSR | S_IWUSR | S_IXUSR;
	else if (!S_ISLNK(st.st_mode) && is_leaf && leaf == RESCUE_LEAF_ACCESS)
		want |= S_IRUSR | S_IWUSR;
	if (want == mode) goto out;

	if (s->n_saved >= RESCUE_MAX_SAVED) { s->overflow = 1; goto out; }
	if (chmod_inode(pin, fd, path, want) < 0) goto out;
	s->saved[s->n_saved++] = (struct rescue_saved){
		.route      = (unsigned short)ri,
		.prefix_len = (unsigned short)prefix_len,
		.mode       = mode,
		.pin        = pin,
		.dev        = (unsigned long)st.st_dev,
		.ino        = (unsigned long)st.st_ino,
	};
	return 1;
out:
	if (pin >= 0) tawc_close(pin);
	return found;
}

/* Walk a recorded route: the base fd, then each path prefix. Returns 1
 * when any component is app-owned. */
static int widen_route(struct rescue_slot *s, int ri, unsigned int uid,
		       enum rescue_leaf leaf)
{
	struct rescue_route *r = &s->routes[ri];
	int found = widen_one(s, ri, 0, r->base_fd, NULL, uid, leaf, 0);

	size_t i = 0;
	while (i < r->len && !s->overflow) {
		while (i < r->len && r->path[i] == '/') i++;
		size_t start = i;
		while (i < r->len && r->path[i] != '/') i++;
		size_t end = i;
		if (end == start) break;
		size_t j = end;
		while (j < r->len && r->path[j] == '/') j++;
		int is_leaf = (j >= r->len);
		if (is_leaf && leaf == RESCUE_LEAF_NONE) break;

		char c = r->path[end];
		r->path[end] = 0;
		found |= widen_one(s, ri, end, r->base_fd, r->path, uid,
				   leaf, is_leaf);
		r->path[end] = c;
	}
	return found;
}

/* Put every widened mode back, deepest first: restoring a parent that
 * loses its search bit before its child would strand the child. */
static void restore_slot(struct rescue_slot *s)
{
	for (int k = s->n_saved - 1; k >= 0; k--) {
		struct rescue_saved *sv = &s->saved[k];
		struct rescue_route *r  = &s->routes[sv->route];
		const char *path = NULL;
		char c = r->path[sv->prefix_len];
		if (sv->prefix_len) {
			r->path[sv->prefix_len] = 0;
			path = r->path;
		}
		(void)chmod_inode(sv->pin, r->base_fd, path, sv->mode);
		r->path[sv->prefix_len] = c;
		if (sv->pin >= 0) tawc_close(sv->pin);
	}
	s->n_saved = 0;
}

void tawcroot_rescue_restore(void)
{
	int idx = slot_find();
	if (idx < 0) return;
	restore_slot(&g_slots[idx]);
	slot_release(idx, current_tid());
}

static struct rescue_saved *saved_find(unsigned long dev, unsigned long ino)
{
	int idx = slot_find();
	if (idx < 0) return 0;
	for (int k = 0; k < g_slots[idx].n_saved; k++)
		if (g_slots[idx].saved[k].dev == dev &&
		    g_slots[idx].saved[k].ino == ino)
			return &g_slots[idx].saved[k];
	return 0;
}

unsigned int tawcroot_rescue_guest_mode(unsigned long dev, unsigned long ino,
					unsigned int mode)
{
	const struct rescue_saved *sv = saved_find(dev, ino);
	return sv ? (mode & ~07777u) | sv->mode : mode;
}

long tawcroot_rescue_chmod(int fd, const char *path, unsigned int mode)
{
	int idx = slot_find();
	long pin = -1;
	if (idx >= 0 && g_slots[idx].n_saved > 0) {
		pin = tawc_openat(fd, path, O_PATH | O_CLOEXEC, 0);
		if (pin >= 0) restore_slot(&g_slots[idx]);
	}
	long rv = chmod_inode(pin < 0 ? -1 : (int)pin, fd, path, mode);
	if (pin >= 0) tawc_close((int)pin);
	return rv;
}

/* Widen every recorded route. Returns 1 when the caller should retry.
 *
 * Retry whenever the walk saw an app-owned component, even if nothing
 * actually needed widening: a concurrent rescuer may have widened the
 * same directory already, and skipping the re-run would turn that race
 * into a spurious EACCES. A denial we can't own (SELinux, a bind into
 * /dev or /sdcard) finds nothing and keeps the original errno with no
 * second attempt. `overflow` means a route didn't fit, or the widening
 * ran out of save slots partway — the route isn't fully open, so a
 * retry would be noise. The caller restores either way. */
static int rescue_widen(struct rescue_slot *s, enum rescue_leaf leaf)
{
	if (s->overflow || s->n_routes == 0) return 0;
	long uid = tawc_getuid();
	if (uid < 0) return 0;

	int found = 0;
	for (int i = 0; i < s->n_routes; i++)
		found |= widen_route(s, i, (unsigned int)uid, leaf);
	return found && !s->overflow;
}

/* `fn` came back EACCES at virtual euid 0: re-run it recording routes,
 * then widen and re-run while that makes progress. */
static long rescue_run(tawcroot_handler_fn fn,
		       const tawcroot_syscall_args *args, ucontext_t *uc,
		       enum rescue_leaf leaf, long rv)
{
	long tid = current_tid();
	int idx = slot_claim(tid);
	if (idx < 0) return rv;
	struct rescue_slot *s = &g_slots[idx];

	rv = fn(args, uc);
	for (int pass = 0; pass < RESCUE_PASSES && rv == TAWC_EACCES; pass++) {
		/* An exec handler gives the slot up before it commits. */
		if (!slot_owned(idx, tid)) return rv;
		int before = s->n_saved;
		if (!rescue_widen(s, leaf)) break;
		/* Past the first round, only new widening is worth a run;
		 * the first retries anyway (see rescue_widen). */
		if (pass > 0 && s->n_saved == before) break;
		rv = fn(args, uc);
	}
	if (!slot_owned(idx, tid)) return rv;
	restore_slot(s);
	slot_release(idx, tid);
	return rv;
}

static int rescue_wanted(long rv)
{
	return rv == TAWC_EACCES && tawcroot_identity_euid() == 0;
}

static long open_in_view_fn(const tawcroot_syscall_args *args,
			    ucontext_t *uc)
{
	(void)uc;
	return tawcroot_open_in_view((const char *)(uintptr_t)args->a);
}

long tawcroot_rescue_open_in_view(const char *guest_path)
{
	long rv = tawcroot_open_in_view(guest_path);
	/* Inside a rescue run already: that one drives the retries. */
	if (!rescue_wanted(rv) || slot_find() >= 0) return rv;
	tawcroot_syscall_args args = { .a = (long)(uintptr_t)guest_path };
	return rescue_run(open_in_view_fn, &args, NULL, RESCUE_LEAF_ACCESS, rv);
}

/* The virtual euid is read only on the EACCES path: a guest that
 * dropped privileges gets the real EACCES (same gate as the fchmodat/
 * fchownat fakes). */
long tawcroot_dispatch_call(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	tawcroot_handler_fn fn = tawcroot_dispatch_get((int)args->nr);
	if (!fn) return TAWC_ENOSYS;
	long rv = fn(args, uc);
	if (!rescue_wanted(rv)) return rv;
	return rescue_run(fn, args, uc, rescue_needs_leaf(args->nr), rv);
}

int tawcroot_rescue_active(void)
{
	return slot_find() >= 0;
}

long tawcroot_rescue_retry(const tawcroot_syscall_args *orig,
			   ucontext_t *uc, long rv)
{
	if (!rescue_wanted(rv) || slot_find() >= 0) return rv;
	tawcroot_handler_fn fn = tawcroot_dispatch_get((int)orig->nr);
	if (!fn) return rv;
	return rescue_run(fn, orig, uc, rescue_needs_leaf(orig->nr), rv);
}
