/* Path translation: guest path → (base_fd, suffix) for *at syscalls,
 * against the "current root view" (rootfs fd + host path, root RO bit,
 * bind table, well-known-symlink memo), which chroot swaps. See
 * notes/tawcroot/path-translation.md.
 */

#pragma once

#include <stddef.h>

/* Current root: O_PATH | O_DIRECTORY, reserved (guest can't close it).
 * Replaced by chroot(2) emulation. The view globals here are read
 * directly only by path.c, chroot.c's write section and single-threaded
 * init; handlers use the tawcroot_view_* accessors. */
extern int tawcroot_rootfs_fd;

/* chroot.c's root-view swap: between these, every view-reading entry
 * point here (translate, reverse translation, the RO checks) waits and
 * retries, so readers see the old view or the new one, never a mix.
 * Single writer; nothing in the section may read the view through them.
 * A fork child of a write in progress rolls the view back (path.c). */
void tawcroot_view_write_begin(void);
void tawcroot_view_write_end(void);

/* Kernel-canonical host path of the current root. */
extern char   tawcroot_rootfs_host_path[4096];
extern size_t tawcroot_rootfs_host_path_len;

/* The whole root view is read-only (the guest chrooted into an RO
 * bind). Ferried across exec in exec_state. */
extern int tawcroot_root_ro;

/* True iff host[0..n) equals `prefix[0..pl)` or lies under it at a
 * component boundary. A prefix of "/" (the `-r /` rootfs, or a bind of
 * host /) covers every absolute path. pl == 0 never matches. */
static inline int tawcroot_host_path_under(const char *host, size_t n,
					   const char *prefix, size_t pl)
{
	if (pl == 0 || pl > n) return 0;
	for (size_t i = 0; i < pl; i++)
		if (host[i] != prefix[i]) return 0;
	return n == pl || host[pl] == '/' || prefix[pl - 1] == '/';
}

/* Consistent reads of the view outside path.c (retried across a
 * chroot swap, like translation). The current rootfs fd; whether
 * host[0..n) lies under the rootfs; and the host path of a view base
 * fd (the rootfs or a bind src) into `out`: its length, -ENOENT for
 * any other fd, -ENAMETOOLONG. */
int  tawcroot_view_rootfs_fd(void);
int  tawcroot_host_path_under_rootfs(const char *host, size_t n);
long tawcroot_view_fd_host_path(int fd, char *out, size_t out_cap);

/* What a translated route (view base fd, suffix) names below the guest
 * directory `dir` (no leading '/'): a pointer into `suffix`, "" for `dir`
 * itself, NULL when it is elsewhere or `fd` is no view base. How the
 * /proc and /dev/shm emulation recognises its paths, whatever links,
 * `..` or relative spelling the guest used. */
const char *tawcroot_view_below(int fd, const char *suffix, const char *dir);

/* Translation result: pass base_fd as dirfd and the suffix as pathname.
 * An empty suffix means base_fd itself (the rootfs root or a bind dst;
 * use AT_EMPTY_PATH or "."). */
typedef struct {
	int   base_fd;
	long  err;       /* 0 or -errno; the view is never escaped */
	int   ro;        /* final route is read-only. Fidelity only (statfs
	                  * ST_RDONLY, linkat EXDEV): enforcement already
	                  * happened in the translator. */
} tawcroot_path_result;

/* How the FINAL component is treated; parents are always followed.
 *
 *  - FOLLOW         open, stat, access, chmod, chdir, exec.
 *  - NOFOLLOW       lstat, readlink, O_NOFOLLOW, AT_SYMLINK_NOFOLLOW:
 *                   the leaf is passed through literally.
 *  - PARENT_CREATE  mkdir, mknod, symlink, O_CREAT: leaf may not exist
 *                   and is not followed.
 *  - PARENT_REMOVE  unlink, rmdir, rename: leaf not followed (unlink
 *                   removes the link itself).
 *
 * A trailing '/' or '/.' follows the leaf even under NOFOLLOW, like the
 * kernel. In the PARENT modes a '/' leaves it alone, and a last
 * component `.` or `..` comes out as "<dir>/.", which the kernel refuses
 * to create, move or remove. */
typedef enum {
	TAWCROOT_PATH_FOLLOW         = 0,
	TAWCROOT_PATH_NOFOLLOW       = 1,
	TAWCROOT_PATH_PARENT_CREATE  = 2,
	TAWCROOT_PATH_PARENT_REMOVE  = 3,
} tawcroot_path_mode;

/* Declared access, enforced against read-only binds at one point in
 * the translator. Zero is WRITE so a forgotten intent fails closed
 * (a visible -EROFS, never a silent write). The PARENT modes count as
 * writes whatever is declared. */
typedef enum {
	TAWCROOT_PATH_INTENT_WRITE  = 0,  /* mutates; leaf must exist */
	TAWCROOT_PATH_INTENT_READ   = 1,  /* observes only */
	TAWCROOT_PATH_INTENT_CREATE = 2,  /* may create the leaf (O_CREAT):
	                                   * EROFS even when the leaf is
	                                   * missing, as the kernel does */
} tawcroot_path_intent;

/* Translate a guest path into `out_suffix[out_cap]` (NUL-terminated on
 * success) that holds no `..`: each one pops the directory the path
 * before it resolves to, as in the kernel, clamped at the root. Relative
 * paths resolve through the kernel cwd (-ENOENT when it is out of
 * view). Rootfs symlinks are resolved in-view, binds route their
 * subtrees, /proc magic links are contained, and a write route into a
 * read-only part of the view is -EROFS. */
tawcroot_path_result tawcroot_path_translate(const char *guest_path,
					     char *out_suffix, size_t out_cap,
					     tawcroot_path_mode mode,
					     tawcroot_path_intent intent);

/* Bind table, one entry per `-b src:dst[:ro]`. Fixed size: no malloc
 * reachable from the handler. */
#define TAWCROOT_MAX_BINDS 32

struct tawcroot_bind {
	int    src_fd;     /* O_PATH | O_DIRECTORY of the host src, reserved */
	int    read_only;
	int    active;     /* 0: dropped by a chroot; routes nothing */
	size_t dst_len;
	char   dst[256];   /* folded, current-root-relative, no leading '/' */
	size_t src_len;    /* 0: no src (never matches in reverse) */
	char   src[256];   /* kernel-canonical host src */
};

extern struct tawcroot_bind tawcroot_binds[TAWCROOT_MAX_BINDS];
extern size_t               tawcroot_n_binds;

/* The view exec ferries to the child, copied in one consistent read.
 * Active binds only; host_len 0 when there is no rootfs. */
struct tawcroot_view_snap {
	size_t host_len;
	char   host[4096];
	int    root_ro;
	size_t n_binds;
	struct {
		char src[256];
		char dst[256];
		int  read_only;
	} binds[TAWCROOT_MAX_BINDS];
};
void tawcroot_view_snapshot(struct tawcroot_view_snap *out);

/* Add a bind before the filter is installed. `dst` is folded (leading
 * '/' optional). -errno when the table is full, src can't be opened,
 * or dst is too long or folds to the root. */
long tawcroot_path_add_bind(const char *src_host, const char *dst_guest,
                            int read_only);

/* Re-anchor the bind table for a chroot to guest directory `new_root`
 * (guest-absolute, in the pre-chroot view). Binds are mount points, so
 * a bind strictly under the new root keeps its tail as the new dst;
 * the bind that IS the new root, binds above it and siblings are
 * deactivated (the new rootfs fd covers the first two). NULL — the new
 * root has no guest name — deactivates every bind. Deactivated binds
 * keep their reserved src fd but route nothing. */
void tawcroot_path_binds_reanchor(struct tawcroot_bind *binds, size_t n_binds,
				  const char *new_root);

/* (Re)build the well-known-symlink memo (lib, lib64, bin, sbin,
 * var/run, ...) for the current rootfs fd: the resolver then skips the
 * readlink for those prefixes. At init and after every chroot. */
void tawcroot_path_memoize_well_known(void);

/* The memo in use, and putting a saved one back (path.c's fork repair
 * of a chroot write). */
const void *tawcroot_path_memo_current(void);
void tawcroot_path_memo_restore(const void *memo);

/* Lexical fold of an absolute path: `.` dropped, `..` clamped at the
 * root, '/' runs collapsed. Output has no leading '/'. -ENOENT for a
 * relative input, -ENAMETOOLONG on overflow. */
long tawcroot_path_fold_absolute(const char *path, char *out, size_t out_cap);

/* Append `rel` to `dir`, the absolute and canonical (symlink-free) path
 * of a directory, in place. Leading `..` in `rel` pop `dir`'s own
 * components, clamped at the root, so they work for a directory that
 * has since been deleted; a last one leaves "/.", so the result still
 * ends in a dot component. -ENAMETOOLONG on overflow. */
long tawcroot_path_join(char *dir, size_t cap, const char *rel);

/* Kernel-canonical host path of `fd` (its /proc/self/fd link, trailing
 * slashes stripped). Returns the length, -EINVAL when /proc gives no
 * absolute path, -ENAMETOOLONG. */
long tawcroot_proc_fd_to_host_path(int fd, char *out, size_t out_cap);

/* Reverse-translate a host path `host[0..n)` into a guest-absolute path
 * by longest-prefix match against the rootfs host path and the active
 * bind srcs (ties: rootfs, then the earlier bind) — the inverse of
 * forward translation. Every host→guest conversion goes through here:
 * dirfd lifts, getcwd, relative-path cwd resolution, fd readlinks and
 * the maps shadow. Output starts with "/" and is NUL-terminated;
 * returns the written length, -ENOENT when outside the view,
 * -ENAMETOOLONG on overflow. */
long tawcroot_host_path_to_guest_abs(const char *host, size_t n,
				     char *out, size_t out_cap);

/* The same, preferring the part of the view a translation routed
 * through (`route_fd`: the rootfs fd or a bind src fd) when `host` lies
 * under it: two binds of one src, or a bind src inside the rootfs, name
 * one host path twice. */
long tawcroot_host_path_to_guest_abs_via(int route_fd, const char *host,
					 size_t n, char *out, size_t out_cap);

/* The same for an fd, and for the kernel cwd. */
long tawcroot_fd_to_guest_abs(int fd, char *out, size_t out_cap);
long tawcroot_cwd_to_guest_abs(char *out, size_t out_cap);

/* Where the cwd was before it was deleted (its name carries /proc's
 * " (deleted)" tag): only good for climbing out with `..`. */
long tawcroot_deleted_cwd_to_guest_abs(char *out, size_t out_cap);

/* Where `fd` lies when its host path is too long for /proc (the
 * ENAMETOOLONG of tawcroot_fd_to_guest_abs): the owner of its nearest
 * probed ancestor /proc can name, which is the fd's own once that
 * ancestor is longer than the rootfs path and every bind src, plus a
 * bind dst's length (so no view root or bind dst lies at or below it).
 * Returns that ancestor's level k > 0 (`..` may climb k levels and stay
 * in the same part; *ro: it is RO), -ENOENT outside the view,
 * -ENAMETOOLONG when undecidable. */
long tawcroot_fd_deep_owner(int fd, int *ro);

/* True iff `host[0..n)` lies, by the same longest-prefix match, in a
 * read-only part of the view: an RO bind src, or the rootfs while
 * tawcroot_root_ro is set. Outside-view paths are 0. Stateless ground
 * truth for the fd-based RO checks: callers feed it the /proc/self/fd
 * readlink of the fd in question. */
int tawcroot_host_path_in_ro_bind(const char *host, size_t n);

/* Any RO surface in the view at all? Gates the per-call RO probes. */
int tawcroot_view_has_ro(void);

/* Open a guest path O_RDONLY | O_CLOEXEC through the view (the host fs
 * when no rootfs is configured). -EISDIR when it names the rootfs or a
 * bind dst itself; -EACCES for anything but a regular file or a
 * directory, like execve, without opening it. For the loader and the exec probe. */
long tawcroot_open_in_view(const char *guest_path);

/* /proc/self/exe synthesis. After our manual load the kernel's exe link
 * names libtawcroot, so the readlink handlers substitute the guest's
 * exe: $ORIGIN lookups, argv[0] checks and prefix discovery (Firefox,
 * glibc) need it. Set before the filter / loader jump; afterwards part
 * of the root view, which chroot re-anchors. */
extern char   tawcroot_guest_exe_path[4096];
extern size_t tawcroot_guest_exe_path_len;

/* Stash `path` canonicalized through the view (NULL clears it). */
void tawcroot_set_guest_exe_path(const char *path);

/* The exe is the ELF open as `fd` (a script's interpreter, say); `path`,
 * what the guest exec'd, stands in when that has no name in the view (a
 * memfd, an unlinked file, an emulated hardlink). */
void tawcroot_set_guest_exe(int fd, const char *path);

/* Copy it out in one consistent read; its length, 0 when there is none. */
size_t tawcroot_view_guest_exe(char *out, size_t cap);

/* For chroot's write section: name the exe in the new root (a guest path
 * in the old view). One outside it keeps its old name, as the kernel
 * reports it. */
void tawcroot_guest_exe_reanchor(const char *new_root);

/* libtawcroot's own host path, so a /proc/self/fd/<n> readlink landing
 * on it (glibc realpath("/proc/self/exe")) can be substituted too.
 * Empty when the readlink failed: no substitution. */
extern char   tawcroot_self_host_path[4096];
extern size_t tawcroot_self_host_path_len;

/* Read /proc/self/exe into tawcroot_self_host_path; at startup and in
 * every --exec-child incarnation. Idempotent. */
void tawcroot_init_self_host_path(void);
