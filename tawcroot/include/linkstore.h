/* Hardlink-emulation store; design, on-disk format and crash-safety
 * argument in notes/tawcroot/link-emulation.md.
 *
 * Android denies link(2) to apps. A hardlinked file's data lives in a
 * link object `<store>/link/<token>` (token = the source inode in
 * decimal, `-<k>` on collision) and every guest name of it is a symlink
 * to the opaque literal `tawcroot:link:<token>`, which the handlers
 * present as N regular-file names sharing one inode.
 *
 * Mutations run under an in-process mutex plus an fcntl lock on
 * `lock`; readers are lock-free. Counts never drop below live names
 * (increment before a name appears, decrement after it is gone), and
 * each multi-step mutation is journaled in the single `intent` slot.
 * All functions are async-signal-safe. */

#pragma once

#include <stddef.h>

#define TAWCROOT_LINK_TOKEN_PREFIX      "tawcroot:link:"
#define TAWCROOT_LINK_TOKEN_PREFIX_LEN  14
/* 20 digits (u64 ino) + "-" + collision counter + NUL, rounded up. */
#define TAWCROOT_LINK_TOKEN_MAX         32
/* Prefix all guest-authored symlink targets are checked against
 * (forgery guard): any target starting with "tawcroot:" is refused,
 * reserving the namespace for future in-band target formats too. */
#define TAWCROOT_LINK_GUARD_PREFIX      "tawcroot:"
#define TAWCROOT_LINK_GUARD_PREFIX_LEN  9

/* Store lifecycle state. */
enum tawcroot_store_state {
	TAWCROOT_STORE_OFF = 0,   /* no store path configured / init failed */
	TAWCROOT_STORE_LATENT,    /* path known; store dir absent — created
	                           * on the first mutation that needs it   */
	TAWCROOT_STORE_READY,     /* fds open, version supported           */
	TAWCROOT_STORE_DEGRADED,  /* version newer than supported: token
	                           * detection stays on, mutations refuse  */
};

/* link/ dirfd (reserved) while the store is open, else -1; a
 * translation landing here resolved through a token. */
extern int tawcroot_store_link_fd;

/* Canonical host path of the store dir (…/distros/<id>/tawcroot),
 * ferried through exec_state: a guest chroot changes the view, never
 * the store. Empty = OFF. */
extern char   tawcroot_store_host_path[4096];
extern size_t tawcroot_store_host_path_len;

/* st_dev of the open store (0 while closed): cheap early-out for
 * fd-based probes — link objects can only live on the store's fs. */
extern unsigned long tawcroot_store_dev;

/* From supervisor init (single-threaded). NULL: emulation off (v1
 * fallback). An existing store is opened, version-checked and repaired
 * if a holder died mid-op; a missing one stays LATENT until the first
 * link. Errors degrade to OFF. */
void tawcroot_linkstore_configure(const char *store_host_path);

int tawcroot_linkstore_state(void);

/* tmp/ dirfd (store created on demand) for O_TMPFILE scratch that
 * must not depend on rootfs modes (shm.c). -errno without a store. */
long tawcroot_linkstore_tmp_dirfd(void);

/* The link/ dirfd for token detection, opening a LATENT store in place
 * if another process has created it since (a shell whose `ln` child
 * minted the store must see the new names). -1 when no store is open;
 * the fd also in DEGRADED, so mutating callers check READY themselves.
 * While LATENT: one lock-free fstatat, then the mutex only once the
 * store exists, and bounded (~20 ms, then -1 for this call): a reader
 * never wedges on a holder that can't release. */
int tawcroot_linkstore_latent_upgrade(void);

/* Pure: does `target` (NUL-terminated symlink target text) carry the
 * opaque token form? On match returns 1 and points *tok_out at the
 * token bytes inside `target`. */
int tawcroot_link_target_is_token(const char *target, const char **tok_out);

/* One readlinkat of (dirfd, suffix): 1 and `tok` for a token symlink,
 * 0 for anything else (ENOENT, not a symlink), <0 on other errors. */
long tawcroot_link_leaf_token(int dirfd, const char *suffix,
			      char *tok, size_t tok_cap);

/* st_nlink for an emulated name: the sidecar count, or 2 when the
 * sidecar is missing/garbled (degraded but data-safe — such clusters
 * are also never deleted). */
unsigned long tawcroot_link_count_for_stat(const char *tok);

/* Is host-absolute `path` exactly `<store>/link/<token>`? 1 and `tok`
 * on a match. linkat's backstop for fd-shaped sources the resolver never
 * sees: NEW of a store resident would rename the object out of link/. */
int tawcroot_link_host_path_token(const char *path, char *tok,
				  size_t tok_cap);

/* Same for `<store>/tmp/<name>` (linkable O_TMPFILEs). */
int tawcroot_link_host_path_tmp(const char *path, char *name,
				size_t name_cap);

/* Linkable O_TMPFILE: publishing links a nameless inode, and the
 * rename-based emulation needs a name, so the file is created at
 * tmp/<ino>. (dfd, dsuf) is the guest's directory operand, only probed
 * for the kernel's ENOENT/ENOTDIR; `flags` lack the O_TMPFILE bits.
 * An fd, -errno, or -EAGAIN: no store, the caller opens a plain
 * O_TMPFILE (a later publish gets EXDEV). */
long tawcroot_link_tmpfile_open(int dfd, const char *dsuf, int flags,
				int mode);

/* Publish a tmp/ object at a guest name: one NOREPLACE rename (linkat's
 * EEXIST); the open fd keeps the inode. No lock: tmp/ is uncounted. */
long tawcroot_link_publish_tmp(const char *name, int dfd, const char *dsuf);

/* Drop tmp/ entries older than 7 days, once per top-level session start.
 * Not eagerly: guests can outlive sessions; the worst mistake turns a
 * temp's eventual publish into EXDEV. */
void tawcroot_linkstore_tmp_sweep(void);

/* Mutations; 0 or a kernel-shaped -errno for the guest.
 * add: name (dfd, dsuf) for existing cluster `tok`; EEXIST when taken.
 * del: remove emulated name (dfd, dsuf); a name a racing rename swapped
 *      is removed without a decrement. Without a usable store: a plain
 *      unlink (the object leaks).
 * new: first link — src becomes the object, both names token symlinks.
 *      EXDEV when src can't reach the store by rename (cross-fs bind);
 *      EPERM without a usable store. Both mean "use v1". */
long tawcroot_link_add(const char *tok, int dfd, const char *dsuf);
long tawcroot_link_del(const char *tok, int dfd, const char *dsuf);
long tawcroot_link_new(int sfd, const char *ssuf, int dfd, const char *dsuf);

/* rename onto an emulated name: the rename under the lock, then the
 * clobbered cluster's decrement (re-probed under the lock). No intent:
 * rename must stay one atomic replace, and its crash windows are leaks.
 * `rflags` never hold NOREPLACE/EXCHANGE. No usable store: plain rename. */
long tawcroot_link_clobber(int ofd, const char *osuf,
			   int nfd, const char *nsuf,
			   unsigned int rflags);

/* Lock and run recovery now (configure's crash check; the kill-matrix
 * tests). 0 or -errno. */
long tawcroot_linkstore_recover_now(void);
