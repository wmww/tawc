/* /proc shadow synthesis + /proc/self path classification.
 *
 * A handful of /proc files need a synthesized stand-in before the guest
 * may open them — either because the kernel's content leaks host paths
 * the guest's world view doesn't contain (/proc/self/maps), or because
 * Android's sandbox makes the real file unreadable in a way guests
 * mishandle (/proc/sys/kernel/overflow{uid,gid}, /proc/bus/pci/devices,
 * /proc/stat, /proc/version, /proc/uptime, /proc/loadavg). See the
 * comments on each synthesizer for the per-file story. Shadows cover
 * metadata too — stat/statx/access are synthesized from the same
 * classifier, not passed to the (denied) real inode.
 *
 * Everything here is async-signal-safe (raw syscalls, no allocation
 * outside anonymous mmaps that are unmapped before return).
 */

#pragma once

#include <stddef.h>

struct stat;
struct statx;

/* Which shadowed /proc file absolute `path` names, if any. One
 * classifier feeds all four surfaces below (open, stat, statx, access)
 * so they cannot drift: a file that stats but won't open is a worse lie
 * than one that fails both ways. A new shadow is one kind, one open
 * case and one content case; hosted_proc_shadow_open_stat_lockstep
 * fails if only one lands. */
#define TAWCROOT_PROC_SHADOW_NONE        0
#define TAWCROOT_PROC_SHADOW_MAPS        1  /* /proc/<own>/maps */
#define TAWCROOT_PROC_SHADOW_OVERFLOWUID 2  /* /proc/sys/kernel/overflowuid */
#define TAWCROOT_PROC_SHADOW_OVERFLOWGID 3  /* ...overflowgid */
#define TAWCROOT_PROC_SHADOW_PCI_DEVICES 4  /* /proc/bus/pci/devices */
#define TAWCROOT_PROC_SHADOW_STAT        5  /* /proc/stat */
#define TAWCROOT_PROC_SHADOW_VERSION     6  /* /proc/version */
#define TAWCROOT_PROC_SHADOW_UPTIME      7  /* /proc/uptime */
#define TAWCROOT_PROC_SHADOW_LOADAVG     8  /* /proc/loadavg */
#define TAWCROOT_PROC_SHADOW_KIND_MAX    8
int tawcroot_proc_shadow_classify(const char *path);

/* Synthesize the shadow fd for a classified kind. Returns the new fd or
 * a synthesizer -errno; TAWCROOT_PROC_SHADOW_NONE is a caller bug and
 * answers -EINVAL. */
long tawcroot_proc_shadow_open(int kind);

/* The maps shadow's rewriter, line by line: the path field (everything
 * after the inode column) goes through tawcroot_host_path_to_guest_abs
 * when it is in view, and emitted verbatim otherwise (bracketed pseudo-paths,
 * anonymous mappings, host paths outside the view). A " (deleted)" tag
 * is re-attached after the translated path. A final line without '\n'
 * is rewritten like any other.
 *
 * Returns the bytes written, or -ENOSPC if `out` is too small. The
 * output is not NUL-terminated. */
long tawcroot_proc_maps_rewrite(const char *in, size_t in_len,
				char *out, size_t out_cap);

/* Metadata surfaces for a classified kind. `stat`/`statx` describe a
 * procfs regular file (0444, root-owned, size 0) WITHOUT building the
 * memfd — synthesizing content on every stat would re-read and rewrite
 * the whole maps file for an `ls -l /proc/self`. `access` answers 0 for
 * F_OK/R_OK and -EACCES for any W_OK/X_OK bit. */
long tawcroot_proc_shadow_stat(int kind, struct stat *out);
long tawcroot_proc_shadow_statx(int kind, unsigned int mask,
				struct statx *out);
long tawcroot_proc_shadow_access(int kind, int mode);

/* Classification of the /proc links the readlink handler synthesizes or
 * post-processes. Pid ownership (a /proc/<n>/status read) is resolved
 * only for the kinds that need it; fd links skip it. */
#define TAWCROOT_PROC_LINK_NONE      0  /* not a magic link we handle */
#define TAWCROOT_PROC_LINK_EXE_SELF  1  /* /proc/<own>/exe */
#define TAWCROOT_PROC_LINK_EXE_OTHER 2  /* /proc/<other-pid>/exe */
#define TAWCROOT_PROC_LINK_CWD       3  /* /proc/<own>/cwd */
#define TAWCROOT_PROC_LINK_FD        4  /* /proc/<any-pid>/fd/<n> */
int tawcroot_proc_link_classify(const char *path);

/* tawcroot_proc_link_classify(path) == TAWCROOT_PROC_LINK_EXE_SELF. */
int tawcroot_is_proc_self_exe(const char *path);

/* If `path` is /proc/(self|thread-self|<own pid/tid>)/[task/<tid>/]fd/<n>,
 * returns n; else -1. For triggers that act on the named fd itself. */
int tawcroot_proc_self_fd_num(const char *path);

/* Byte length of the magic-link prefix of a /proc-RELATIVE suffix (no
 * leading "/proc/"), 0 if none:
 *
 *   (self|thread-self|<pid>)/(task/<tid>/)?(fd|map_files)/<entry>
 *   (self|thread-self|<pid>)/(task/<tid>/)?(cwd|root|exe)
 *
 * These are the shapes where the kernel acts on (or resolves through)
 * the host inode the link names rather than on a procfs file. Shares
 * the pid/task grammar with the classifiers above.
 *
 * `*kind` gets the policy (path.c). The link is traversed when the
 * operation acts on what it points at: a remainder follows it, or
 * `follow` (FOLLOW mode) and it is the leaf. Untraversed, only HIDDEN
 * is reported, else NONE.
 *
 *   HIDDEN    our own fd/<n> for a reserved n (fdtab.h): -ENOENT, as
 *             for a closed fd, in every mode.
 *   FD_OWN    our own fd/<n> or map_files/<e>: the guest holds that fd.
 *             A bare leaf is the kernel's (re-open; /dev/stdin and
 *             /dev/fd/<n> for pipes and sockets); a remainder is
 *             re-translated in view when the target is in view.
 *   ROOT_OWN  our own root: the kernel resolves it to the HOST root, so
 *             it is rewritten to the guest root instead.
 *   EXE_OWN   our own exe: names libtawcroot.so to the kernel, so it
 *             is rewritten to tawcroot_guest_exe_path.
 *   CONTAIN   anything else (cwd, other processes' links but exe): the
 *             target must be in view; a remainder is re-translated
 *             there. Another process's exe is NONE: the kernel's.
 *
 * Ownership of a numeric pid that isn't ours costs a /proc/<n>/status
 * read, paid only for a traversal or a reserved fd number. */
#define TAWCROOT_PROC_MAGIC_NONE      0
#define TAWCROOT_PROC_MAGIC_FD_OWN    1
#define TAWCROOT_PROC_MAGIC_ROOT_OWN  2
#define TAWCROOT_PROC_MAGIC_CONTAIN   3
#define TAWCROOT_PROC_MAGIC_HIDDEN    4
#define TAWCROOT_PROC_MAGIC_EXE_OWN   5
size_t tawcroot_proc_magic_link_classify(const char *suf, int follow,
					 int *kind);

/* Fast-out for fd-relative accesses: can this relative leaf even
 * compose into a /proc path we shadow? Cheap first-byte test that skips
 * the readlinkat for the vast majority of fd-relative opens and stats. */
int tawcroot_could_be_proc_relative(const char *p);

/* Compose `dirfd`'s host path (via /proc/self/fd/<n>) with a relative
 * guest path into `out`, for re-classifying fd-relative /proc accesses
 * (e.g. openat(proc_dir_fd, "self/maps", ...)). Returns the composed
 * length or -errno. `dirfd` must be a real fd (not AT_FDCWD); the
 * guest path must be relative. */
long tawcroot_compose_fd_relative(int dirfd, const char *gpath_str,
				  char *out, size_t cap);
