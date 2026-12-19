/* Hardlink-emulation fidelity matrix (hosted layer).
 *
 * Every test drives the real dispatch handlers with the raw-hook
 * failing host linkat with EPERM — exactly what the Android
 * untrusted_app SELinux denial does — while all other syscalls hit a
 * real tmpdir rootfs plus a real store dir (sibling of the rootfs).
 * Covers the guest-observable contract from
 * notes/tawcroot/link-emulation.md: shared inode, live st_nlink,
 * any-order unlink, publish/backup idioms, rename-over, same-token
 * rename no-op, RENAME_EXCHANGE, forgery guard, d_type rewrite,
 * version-gate degradation, and legacy-v1 coexistence. */

#include <cleat/test.h>

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dirent.h>

#include "hosted.h"
#include "../integration/rootfs_helpers.h"

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "linkstore.h"
#include "path.h"
#include "sysnr.h"

/* ------------------------------------------------------------------ */
/* Store helpers                                                       */

#include "linkstore_fixture.h"

/* Fail host linkat with EPERM (the SELinux denial) while installed. */
static bool eperm_linkat_hook(long nr, const long args[6], long *ret)
{
	(void)args;
	if (nr != TAWC_SYS_linkat) return false;
	*ret = TAWC_EPERM;
	return true;
}

static void install_eperm_linkat(void)
{
	tawcroot_test_raw_hook = eperm_linkat_hook;
}

/* Count entries in <store>/link (objects + sidecars). -1 = no dir. */
static int store_link_entries(void)
{
	char p[4400];
	snprintf(p, sizeof p, "%s/link", g_store);
	return rh_count_dir_entries(p);
}

static void write_file(TestCtx *test_ctx, const char *gpath,
		       const char *content)
{
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, gpath,
			 O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
	test_true(fd >= 0);
	test_true(write((int)fd, content, strlen(content)) ==
		  (ssize_t)strlen(content));
	test_int_eq(close((int)fd), 0);
}

static void check_content(TestCtx *test_ctx, const char *gpath,
			  const char *want)
{
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, gpath, O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[128] = {0};
	long n = read((int)fd, buf, sizeof buf - 1);
	test_true(n >= 0);
	test_int_eq(close((int)fd), 0);
	test_str_eq(buf, want);
}

static long lstat_guest(const char *gpath, struct stat *st)
{
	tawcroot_handler_fn fn = tawcroot_dispatch_get(TAWC_SYS_fstatat);
	tawcroot_syscall_args a = {
		.nr = TAWC_SYS_fstatat, .a = AT_FDCWD, .b = (long)gpath,
		.c = (long)st, .d = AT_SYMLINK_NOFOLLOW,
	};
	return fn(&a, NULL);
}

/* Make the emulated pair `src` + `dst` under EPERM injection. */
static void make_pair(TestCtx *test_ctx, const char *src, const char *dst)
{
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, src,
			   AT_FDCWD, dst, 0, 0), 0);
	tawcroot_test_raw_hook = NULL;
}

/* A test with a fresh rootfs view and a LATENT store at `g_store`. */
#define ls_test(name)                                                   \
	static void ls_##name(TestCtx *test_ctx, th_view *v);           \
	test(name)                                                      \
	{                                                               \
		th_view view;                                           \
		th_setup(&view, "ls");                                  \
		store_setup(&view);                                     \
		ls_##name(test_ctx, &view);                             \
		store_teardown();                                       \
		th_teardown(&view);                                     \
	}                                                               \
	static void ls_##name([[maybe_unused]] TestCtx *test_ctx,       \
			      [[maybe_unused]] th_view *v)

/* Make the pair in a forked "other process" so this one stays LATENT —
 * a shell whose `ln` child creates the store. */
static void mint_pair_in_sibling(TestCtx *test_ctx, const char *src,
				 const char *dst)
{
	pid_t pid = fork();
	test_true(pid >= 0);
	if (pid == 0) {
		tawcroot_test_raw_hook = eperm_linkat_hook;
		tawcroot_handler_fn fn = tawcroot_dispatch_get(TAWC_SYS_linkat);
		tawcroot_syscall_args a = {
			.nr = TAWC_SYS_linkat, .a = AT_FDCWD, .b = (long)src,
			.c = AT_FDCWD, .d = (long)dst, .e = 0,
		};
		_exit(fn && fn(&a, NULL) == 0 ? 0 : 1);
	}
	int wst = -1;
	test_true(waitpid(pid, &wst, 0) == pid);
	test_true(WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_LATENT);
}

/* ------------------------------------------------------------------ */
/* Core fidelity                                                       */

ls_test(linkstore_first_link_shared_inode_and_nlink)
{
	write_file(test_ctx, "/run/f", "payload\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* Both names: NOFOLLOW stats report a regular file, shared
	 * st_ino, st_nlink 2 */
	struct stat a, b;
	test_int_eq(lstat_guest("/run/f", &a), 0);
	test_int_eq(lstat_guest("/run/l1", &b), 0);
	test_true(S_ISREG(a.st_mode));
	test_true(S_ISREG(b.st_mode));
	test_true(a.st_ino == b.st_ino);
	test_int_eq((long)a.st_nlink, 2);
	test_int_eq((long)b.st_nlink, 2);

	/* FOLLOW stat agrees. */
	struct stat fa;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/f",
			   &fa, 0, 0, 0), 0);
	test_true(S_ISREG(fa.st_mode));
	test_int_eq((long)fa.st_nlink, 2);
	test_true(fa.st_ino == a.st_ino);

	/* Content readable through both names. */
	check_content(test_ctx, "/run/f", "payload\n");
	check_content(test_ctx, "/run/l1", "payload\n");

	/* readlink says "regular file". */
	char lnk[64];
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/run/f",
			   lnk, sizeof lnk, 0, 0), TAWC_EINVAL);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/run/l1",
			   lnk, sizeof lnk, 0, 0), TAWC_EINVAL);

	/* Intent slot is clean after a completed op. */
	char ip[4400];
	snprintf(ip, sizeof ip, "%s/intent", g_store);
	test_int_eq(access(ip, F_OK), -1);
}

ls_test(linkstore_shared_write_visible_through_other_name)
{
	write_file(test_ctx, "/run/f", "old\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* Writing through one name is visible through the other —
	 * the copy-on-link alternative gets this wrong. */
	write_file(test_ctx, "/run/l1", "new-bytes\n");
	check_content(test_ctx, "/run/f", "new-bytes\n");
}

ls_test(linkstore_publish_pattern_git)
{
	/* git object finalize: link(tmp, final); unlink(tmp). */
	write_file(test_ctx, "/tmp/obj", "objectdata\n");
	make_pair(test_ctx, "/tmp/obj", "/run/final");
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/tmp/obj",
			   0, 0, 0, 0), 0);

	struct stat st;
	test_int_eq(lstat_guest("/tmp/obj", &st), TAWC_ENOENT);
	test_int_eq(lstat_guest("/run/final", &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq((long)st.st_nlink, 1);
	check_content(test_ctx, "/run/final", "objectdata\n");
}

ls_test(linkstore_any_order_unlink_and_object_reclaim)
{
	/* cp -al-style farm: one file, three extra names. */
	write_file(test_ctx, "/run/f", "farm\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/l1",
			   AT_FDCWD, "/run/l2", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/etc/l3", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;

	struct stat st;
	test_int_eq(lstat_guest("/run/l2", &st), 0);
	test_int_eq((long)st.st_nlink, 4);

	/* Unlink in "wrong" order: the original name first. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/f",
			   0, 0, 0, 0), 0);
	check_content(test_ctx, "/run/l2", "farm\n");
	test_int_eq(lstat_guest("/etc/l3", &st), 0);
	test_int_eq((long)st.st_nlink, 3);

	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l2",
			   0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/etc/l3",
			   0, 0, 0, 0), 0);
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_int_eq((long)st.st_nlink, 1);
	check_content(test_ctx, "/run/l1", "farm\n");

	/* Last name gone → object + sidecar reclaimed. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1",
			   0, 0, 0, 0), 0);
	test_int_eq(store_link_entries(), 0);
}

ls_test(linkstore_link_dst_eexist)
{
	write_file(test_ctx, "/run/f", "x\n");
	write_file(test_ctx, "/run/occupied", "y\n");
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/run/occupied", 0, 0), TAWC_EEXIST);
	/* Linking an emulated name onto an occupied dst too. */
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/run/l1", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/l1",
			   AT_FDCWD, "/run/occupied", 0, 0), TAWC_EEXIST);
	tawcroot_test_raw_hook = NULL;

	/* Source untouched, still an emulated pair. */
	struct stat st;
	test_int_eq(lstat_guest("/run/f", &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq((long)st.st_nlink, 2);
	check_content(test_ctx, "/run/occupied", "y\n");
}

ls_test(linkstore_backup_pattern_rename_over)
{
	/* backup idiom: link(f, f.bak); rename(new, f). */
	write_file(test_ctx, "/run/f", "v1\n");
	make_pair(test_ctx, "/run/f", "/run/f.bak");
	write_file(test_ctx, "/run/new", "v2\n");
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/new",
			   AT_FDCWD, "/run/f", 0, 0), 0);

	/* Old name reads the new bytes; the backup keeps the old bytes. */
	check_content(test_ctx, "/run/f", "v2\n");
	check_content(test_ctx, "/run/f.bak", "v1\n");
	struct stat st;
	test_int_eq(lstat_guest("/run/f", &st), 0);
	test_true(S_ISREG(st.st_mode));  /* plain file now */
	test_int_eq(lstat_guest("/run/f.bak", &st), 0);
	test_int_eq((long)st.st_nlink, 1);

	/* Clobbering the last name reclaims the object. */
	write_file(test_ctx, "/run/new2", "v3\n");
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/new2",
			   AT_FDCWD, "/run/f.bak", 0, 0), 0);
	check_content(test_ctx, "/run/f.bak", "v3\n");
	test_int_eq(store_link_entries(), 0);
}

ls_test(linkstore_same_token_rename_is_noop)
{
	write_file(test_ctx, "/run/f", "z\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* POSIX: rename of two names of the same inode is a successful
	 * no-op — both names remain. */
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/run/l1", 0, 0), 0);
	struct stat a, b;
	test_int_eq(lstat_guest("/run/f", &a), 0);
	test_int_eq(lstat_guest("/run/l1", &b), 0);
	test_true(a.st_ino == b.st_ino);
	test_int_eq((long)a.st_nlink, 2);

	/* NOREPLACE onto an existing (emulated) name: EEXIST. */
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/run/l1", RENAME_NOREPLACE, 0),
		    TAWC_EEXIST);
}

ls_test(linkstore_rename_moves_emulated_name)
{
	write_file(test_ctx, "/run/f", "m\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* Moving an emulated name (and even its whole directory) never
	 * breaks the link — opaque targets are location-independent. */
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/l1",
			   AT_FDCWD, "/etc/sub/l1-moved", 0, 0), 0);
	check_content(test_ctx, "/etc/sub/l1-moved", "m\n");
	struct stat st;
	test_int_eq(lstat_guest("/etc/sub/l1-moved", &st), 0);
	test_int_eq((long)st.st_nlink, 2);

	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/etc/sub",
			   AT_FDCWD, "/run/subdir", 0, 0), 0);
	check_content(test_ctx, "/run/subdir/l1-moved", "m\n");
}

ls_test(linkstore_rename_exchange_passthrough)
{
	write_file(test_ctx, "/run/f", "one\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	write_file(test_ctx, "/run/plain", "two\n");

	/* emulated ↔ plain */
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/run/plain", RENAME_EXCHANGE, 0), 0);
	check_content(test_ctx, "/run/f", "two\n");
	check_content(test_ctx, "/run/plain", "one\n");
	struct stat st;
	test_int_eq(lstat_guest("/run/plain", &st), 0);
	test_int_eq((long)st.st_nlink, 2);

	/* emulated ↔ emulated (two clusters) */
	write_file(test_ctx, "/run/g", "gee\n");
	make_pair(test_ctx, "/run/g", "/run/gl");
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/plain",
			   AT_FDCWD, "/run/gl", RENAME_EXCHANGE, 0), 0);
	check_content(test_ctx, "/run/plain", "gee\n");
	check_content(test_ctx, "/run/gl", "one\n");
}

ls_test(linkstore_open_nofollow_semantics)
{
	write_file(test_ctx, "/run/f", "nf\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* O_CREAT|O_EXCL on an emulated name: EEXIST (a regular file is
	 * there). */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/l1",
			   O_WRONLY | O_CREAT | O_EXCL, 0644, 0, 0),
		    TAWC_EEXIST);

	/* Plain O_CREAT opens the existing "file". */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/l1",
			 O_RDONLY | O_CREAT, 0644, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
}

ls_test(linkstore_dangling_token_degrades_safely)
{
	write_file(test_ctx, "/run/f", "d\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* Simulate host-copy data loss: delete the object (and sidecar)
	 * out from under the names. */
	char lp[4400];
	snprintf(lp, sizeof lp, "%s/link", g_store);
	test_true(rh_unlink_by_suffix(lp, ""));  /* all entries */

	/* FOLLOW resolution: ENOENT ("not linked yet"). */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/l1",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);
	/* O_CREAT must NOT create a fresh uncounted object in link/. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/l1",
			   O_WRONLY | O_CREAT, 0644, 0, 0), TAWC_ENOENT);
	test_int_eq(store_link_entries(), 0);

	/* The dangling name stays visible (as a symlink) and unlinkable
	 * so cleanup tools still work. */
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1",
			   0, 0, 0, 0), 0);
	test_int_eq(lstat_guest("/run/l1", &st), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/f",
			   0, 0, 0, 0), 0);
}

ls_test(linkstore_forgery_guard)
{
	/* Guests can never author a target in the tawcroot: namespace. */
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "tawcroot:link:1234",
			   AT_FDCWD, "/run/forged", 0, 0, 0), TAWC_EPERM);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "tawcroot:future:x",
			   AT_FDCWD, "/run/forged", 0, 0, 0), TAWC_EPERM);
	struct stat st;
	test_int_eq(lstat_guest("/run/forged", &st), TAWC_ENOENT);

	/* Near-misses stay allowed. */
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "tawcrootx:link:1",
			   AT_FDCWD, "/run/ok1", 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/etc/probe",
			   AT_FDCWD, "/run/ok2", 0, 0, 0), 0);
}

ls_test(linkstore_dirent_dtype_rewrite)
{
	write_file(test_ctx, "/run/f", "t\n");
	write_file(test_ctx, "/run/regular", "r\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/etc/probe",
			   AT_FDCWD, "/run/plainlink", 0, 0, 0), 0);

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(dfd >= 0);
	unsigned char buf[4096];
	long n = th_sys(TAWC_SYS_getdents64, dfd, buf, sizeof buf, 0, 0, 0);
	test_true(n > 0);
	test_int_eq(close((int)dfd), 0);

	/* Every DT_LNK in a rootfs-view dir becomes DT_UNKNOWN — emulated
	 * names (both, NEW converts the source too) must not advertise
	 * symlink-ness to type-trusting walkers, at the accepted cost of
	 * degrading plain symlinks too. */
	test_int_eq(th_dirent_type(buf, n, "l1", 0), DT_UNKNOWN);
	test_int_eq(th_dirent_type(buf, n, "f", 0), DT_UNKNOWN);
	test_int_eq(th_dirent_type(buf, n, "plainlink", 0), DT_UNKNOWN);
	test_int_eq(th_dirent_type(buf, n, "regular", 0), DT_REG);
}

#if defined(__x86_64__)
ls_test(linkstore_dirent_dtype_rewrite_legacy_getdents)
{
	/* Same contract as linkstore_dirent_dtype_rewrite, through legacy
	 * getdents(2): the DT flip must survive the repack into legacy
	 * layout, where d_name starts at 18 and d_type is the record's
	 * LAST byte. Regression for the untrapped-NR-78 gap (emulated
	 * hardlinks advertised DT_LNK to legacy callers). */
	write_file(test_ctx, "/run/f", "t\n");
	write_file(test_ctx, "/run/regular", "r\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(dfd >= 0);
	unsigned char buf[4096];
	long n = th_sys(TAWC_SYS_getdents, dfd, buf, sizeof buf, 0, 0, 0);
	test_true(n > 0);
	test_int_eq(close((int)dfd), 0);

	test_int_eq(th_dirent_type(buf, n, "l1", 1), DT_UNKNOWN);
	test_int_eq(th_dirent_type(buf, n, "f", 1), DT_UNKNOWN);
	test_int_eq(th_dirent_type(buf, n, "regular", 1), DT_REG);
}
#endif

ls_test(linkstore_dirent_dtype_rewrite_in_bind)
{
	/* Same-fs bind dirs need the rewrite too: the NOFOLLOW stat
	 * fixups apply there, so a symlink advertising DT_LNK while
	 * fstatat can say S_IFREG would make type-trusting walkers skip
	 * it. The store must be OPEN for the flip (gate), so mint a pair
	 * first. */
	write_file(test_ctx, "/run/f", "b\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	const char *bind_src = th_add_bind(v, "/usr/share/tawc");
	char hp[4400];
	snprintf(hp, sizeof hp, "%s/lnk", bind_src);
	test_int_eq(symlink("somewhere", hp), 0);

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/usr/share/tawc",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(dfd >= 0);
	unsigned char buf[4096];
	long n = th_sys(TAWC_SYS_getdents64, dfd, buf, sizeof buf, 0, 0, 0);
	test_true(n > 0);
	test_int_eq(close((int)dfd), 0);

	test_int_eq(th_dirent_type(buf, n, "lnk", 0), DT_UNKNOWN);
	test_int_eq(th_dirent_type(buf, n, "probe.txt", 0), DT_REG);
}

ls_test(linkstore_version_gate_newer_store_goes_degraded)
{
	write_file(test_ctx, "/run/f", "vg\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* A newer APK migrated the store under us. */
	char vp[4400];
	snprintf(vp, sizeof vp, "%s/version", g_store);
	test_true(rh_write_text(vp, "2\n"));

	/* Mutations refuse: link is a raw EPERM (no v1 fallback — old
	 * code must not write blind into a newer store), unlink of an
	 * emulated name degrades to a plain unlink (object leaks). */
	write_file(test_ctx, "/run/g", "x\n");
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/g",
			   AT_FDCWD, "/run/gl", 0, 0), TAWC_EPERM);
	tawcroot_test_raw_hook = NULL;
	test_int_eq((long)tawcroot_linkstore_state(),
		    (long)TAWCROOT_STORE_DEGRADED);

	/* Detection stays on: reads still work through the store. */
	check_content(test_ctx, "/run/l1", "vg\n");
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_true(S_ISREG(st.st_mode));

	int entries_before = store_link_entries();
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1",
			   0, 0, 0, 0), 0);
	test_int_eq(lstat_guest("/run/l1", &st), TAWC_ENOENT);
	/* Object leaked, count untouched: nothing in the store changed. */
	test_int_eq(store_link_entries(), entries_before);
}

ls_test(linkstore_v1_artifacts_keep_working)
{
	/* A legacy v1 fallback symlink (guest-absolute path target)
	 * from an existing rootfs: no token, no misdetection — ordinary
	 * symlink behavior. */
	char p[4400];
	snprintf(p, sizeof p, "%s/run/legacy", v->root);
	test_int_eq(symlink("/etc/probe", p), 0);

	check_content(test_ctx, "/run/legacy", "from-rootfs\n");
	struct stat st;
	test_int_eq(lstat_guest("/run/legacy", &st), 0);
	test_true(S_ISLNK(st.st_mode));
	char lnk[64] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/run/legacy",
			lnk, sizeof lnk - 1, 0, 0);
	test_true(n > 0);
	test_str_eq(lnk, "/etc/probe");
}

ls_test(linkstore_store_survives_reconfigure)
{
	write_file(test_ctx, "/run/f", "persist\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* Session restart: re-configure against the existing store dir
	 * (open path, not create path). Links keep working. */
	tawcroot_linkstore_configure(NULL);
	tawcroot_linkstore_configure(g_store);
	test_int_eq((long)tawcroot_linkstore_state(),
		    (long)TAWCROOT_STORE_READY);

	check_content(test_ctx, "/run/l1", "persist\n");
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_int_eq((long)st.st_nlink, 2);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/f",
			   0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1",
			   0, 0, 0, 0), 0);
	test_int_eq(store_link_entries(), 0);
}

/* A store restored onto fresh inodes (distro export/import, any host
 * copy) holds objects whose tokens no longer equal their inodes, so a
 * new file's inode can name an existing object. NEW must pick a
 * suffixed token instead of clobbering it, and must not trust the
 * stale sidecar. */
ls_test(linkstore_new_token_collision_after_copy)
{
	write_file(test_ctx, "/run/old", "old\n");
	make_pair(test_ctx, "/run/old", "/run/old2");

	/* Plant a "baked" object at the token the next file will get. */
	write_file(test_ctx, "/run/f", "fresh\n");
	char host[4400];
	snprintf(host, sizeof host, "%s/run/f", v->root);
	struct stat hst;
	test_int_eq(stat(host, &hst), 0);
	char obj[4600];
	snprintf(obj, sizeof obj, "%s/link/%lu", g_store,
		 (unsigned long)hst.st_ino);
	test_true(rh_write_text(obj, "baked\n"));
	char cnt[4700];
	snprintf(cnt, sizeof cnt, "%s.cnt", obj);
	test_true(rh_write_text(cnt, "0000000007\n"));

	make_pair(test_ctx, "/run/f", "/run/l1");

	/* Guest readlink says "regular file"; check the on-disk token. */
	char lnk[64];
	char want[64];
	snprintf(want, sizeof want, "tawcroot:link:%lu-1",
		 (unsigned long)hst.st_ino);
	char hl1[4400];
	snprintf(hl1, sizeof hl1, "%s/run/l1", v->root);
	long n = readlink(hl1, lnk, sizeof lnk - 1);
	test_true(n > 0);
	lnk[n > 0 ? n : 0] = 0;
	test_str_eq(lnk, want);

	check_content(test_ctx, "/run/f", "fresh\n");
	check_content(test_ctx, "/run/l1", "fresh\n");
	check_content(test_ctx, "/run/old2", "old\n");
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_int_eq((long)st.st_nlink, 2);
	/* The baked object is untouched. */
	char buf[16] = {0};
	FILE *fp = fopen(obj, "r");
	test_true(fp != NULL);
	if (fp) {
		test_true(fgets(buf, sizeof buf, fp) != NULL);
		fclose(fp);
	}
	test_str_eq(buf, "baked\n");
}

ls_test(linkstore_missing_sidecar_reports_two_never_deletes)
{
	write_file(test_ctx, "/run/f", "sc\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	/* Torn/partial host copy: sidecar gone. */
	char lp[4400];
	snprintf(lp, sizeof lp, "%s/link", g_store);
	test_int_eq(rh_count_dir_entries(lp), 2);  /* object + sidecar */
	test_true(rh_unlink_by_suffix(lp, ".cnt"));

	/* Degraded but data-safe: st_nlink reports 2, unlink never
	 * deletes the object. */
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_int_eq((long)st.st_nlink, 2);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1",
			   0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/f",
			   0, 0, 0, 0), 0);
	/* Object survives (leaked, never lost). */
	test_int_eq(store_link_entries(), 1);
}

/* ------------------------------------------------------------------ */
/* Symlink objects, NOFOLLOW surfaces, fd-shaped sources              */

ls_test(linkstore_hardlink_of_symlink_absolute)
{
	write_file(test_ctx, "/run/real", "target-data\n");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/run/real",
			   AT_FDCWD, "/run/s", 0, 0, 0), 0);
	make_pair(test_ctx, "/run/s", "/run/s2");

	/* Both names report the symlink OBJECT: S_IFLNK (real mode, not
	 * hardcoded S_IFREG), shared inode, live count. */
	struct stat a, b;
	test_int_eq(lstat_guest("/run/s", &a), 0);
	test_int_eq(lstat_guest("/run/s2", &b), 0);
	test_true(S_ISLNK(a.st_mode));
	test_true(S_ISLNK(b.st_mode));
	test_true(a.st_ino == b.st_ino);
	test_int_eq((long)a.st_nlink, 2);

	/* readlink forwards the object's real target — the token literal
	 * never reaches guest-readable output. */
	char lnk[64] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/run/s2",
			lnk, sizeof lnk, 0, 0);
	test_int_eq(n, (long)strlen("/run/real"));
	test_true(memcmp(lnk, "/run/real", (size_t)n) == 0);

	/* FOLLOW resolves the spliced target through the GUEST view. */
	check_content(test_ctx, "/run/s2", "target-data\n");
	struct stat f;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/s2",
			   &f, 0, 0, 0), 0);
	test_true(S_ISREG(f.st_mode));

	/* Any-order unlink + reclaim, same as regular clusters. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/s",
			   0, 0, 0, 0), 0);
	test_int_eq(lstat_guest("/run/s2", &b), 0);
	test_true(S_ISLNK(b.st_mode));
	test_int_eq((long)b.st_nlink, 1);
	check_content(test_ctx, "/run/s2", "target-data\n");
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/s2",
			   0, 0, 0, 0), 0);
	test_int_eq(store_link_entries(), 0);
}

ls_test(linkstore_hardlink_of_symlink_relative_target)
{
	/* A RELATIVE object target resolves against each NAME's parent
	 * directory — real hardlinked-symlink semantics. */
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/a",
			   0755, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/b",
			   0755, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/c",
			   0755, 0, 0, 0), 0);
	write_file(test_ctx, "/run/a/t", "A\n");
	write_file(test_ctx, "/run/b/t", "B\n");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "t",
			   AT_FDCWD, "/run/a/s", 0, 0, 0), 0);
	make_pair(test_ctx, "/run/a/s", "/run/b/s2");

	check_content(test_ctx, "/run/a/s", "A\n");
	check_content(test_ctx, "/run/b/s2", "B\n");

	/* A moved name re-anchors the relative target: /run/c has no t,
	 * so the moved name dangles — exactly like a real hardlinked
	 * symlink. */
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/b/s2",
			   AT_FDCWD, "/run/c/s3", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/c/s3",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);
	char lnk[16] = {0};
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/run/c/s3",
			   lnk, sizeof lnk, 0, 0), 1);
	test_true(lnk[0] == 't');
	struct stat st;
	test_int_eq(lstat_guest("/run/c/s3", &st), 0);
	test_true(S_ISLNK(st.st_mode));
	test_int_eq((long)st.st_nlink, 2);
}

/* `..` and the trailing-slash rule through emulated names. The long
 * first lookup leaves the scratch buffers dirty, so a target that is not
 * NUL-terminated shows. */
ls_test(linkstore_dotdot_and_dir_marker_through_tokens)
{
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/d",
			   0755, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/d/sub",
			   0755, 0, 0, 0), 0);
	write_file(test_ctx, "/run/d/t", "in-d\n");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/run/d/sub",
			   AT_FDCWD, "/run/ds", 0, 0, 0), 0);
	make_pair(test_ctx, "/run/ds", "/run/ds2");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "d/t",
			   AT_FDCWD, "/run/fs", 0, 0, 0), 0);
	make_pair(test_ctx, "/run/fs", "/run/fs2");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "d/t/",
			   AT_FDCWD, "/run/fm", 0, 0, 0), 0);
	make_pair(test_ctx, "/run/fm", "/run/fm2");

	char longt[1024];
	memset(longt, '/', sizeof longt - 1);
	longt[sizeof longt - 1] = 0;
	memcpy(longt, "/run", 4);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, longt, AT_FDCWD, "/run/long",
			   0, 0, 0), 0);
	make_pair(test_ctx, "/run/long", "/run/long2");

	struct stat st;
	for (int dirty = 0; dirty < 2; dirty++) {
		if (dirty)
			test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD,
					   "/run/long2", &st, 0, 0, 0), 0);
		check_content(test_ctx, "/run/fs2", "in-d\n");
	}
	check_content(test_ctx, "/run/ds2/../t", "in-d\n");
	/* The marker in the object's own target asks for a directory. */
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/fm2", &st,
			   0, 0, 0), TAWC_ENOTDIR);

	/* A file's name has no `..`, existing or not behind it. */
	write_file(test_ctx, "/run/f", "x\n");
	make_pair(test_ctx, "/run/f", "/run/f2");
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/f2/../f2", &st,
			   0, 0, 0), TAWC_ENOTDIR);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/f2/..", &st,
			   0, 0, 0), TAWC_ENOTDIR);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/f2/x/../..", &st,
			   0, 0, 0), TAWC_ENOTDIR);
}

ls_test(linkstore_nofollow_and_opath_opens_hit_object)
{
	write_file(test_ctx, "/run/f", "nf-data\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	struct stat want;
	test_int_eq(lstat_guest("/run/f", &want), 0);

	/* Plain O_NOFOLLOW: a real hardlink name is a regular file, so
	 * the open must succeed (reactive ELOOP redirect). */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/l1",
			 O_RDONLY | O_NOFOLLOW, 0, 0, 0);
	test_true(fd >= 0);
	char buf[32] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "nf-data\n");
	test_int_eq(close((int)fd), 0);

	/* O_PATH|O_NOFOLLOW: pre-probed — the fd must reference the
	 * OBJECT (regular file, shared inode), not the token symlink. */
	long pfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/l1",
			  O_PATH | O_NOFOLLOW, 0, 0, 0);
	test_true(pfd >= 0);
	struct stat pst;
	test_int_eq(th_sys(TAWC_SYS_fstat, pfd, &pst, 0, 0, 0, 0), 0);
	test_true(S_ISREG(pst.st_mode));
	test_true(pst.st_ino == want.st_ino);
	/* fd-based nlink reports the sidecar count — GNU tar CREATE
	 * registers hardlinks from the fstat of the fd it opened, so the
	 * kernel's nlink-1 here would dissolve hardlink structure at
	 * archive time. */
	test_int_eq((long)pst.st_nlink, 2);
	test_int_eq(close((int)pfd), 0);

	/* A symlink-object cluster still ELOOPs plain O_NOFOLLOW. */
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/run/f",
			   AT_FDCWD, "/run/s", 0, 0, 0), 0);
	make_pair(test_ctx, "/run/s", "/run/s2");
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/s2",
			   O_RDONLY | O_NOFOLLOW, 0, 0, 0), TAWC_ELOOP);
	/* ...but O_PATH|O_NOFOLLOW hands back the symlink object. */
	long sfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/s2",
			  O_PATH | O_NOFOLLOW, 0, 0, 0);
	test_true(sfd >= 0);
	test_int_eq(th_sys(TAWC_SYS_fstat, sfd, &pst, 0, 0, 0, 0), 0);
	test_true(S_ISLNK(pst.st_mode));
	test_int_eq(close((int)sfd), 0);
}

ls_test(linkstore_nofollow_utimensat_lands_on_object)
{
	write_file(test_ctx, "/run/f", "t\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	struct timespec ts[2] = { { 111111, 0 }, { 222222, 0 } };
	test_int_eq(th_sys(TAWC_SYS_utimensat, AT_FDCWD, "/run/f",
			   ts, AT_SYMLINK_NOFOLLOW, 0, 0), 0);

	/* The times must land on the shared OBJECT — visible through the
	 * other name, on both stat modes. */
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_int_eq((long)st.st_mtime, 222222);
	test_int_eq((long)st.st_atime, 111111);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/l1",
			   &st, 0, 0, 0), 0);
	test_int_eq((long)st.st_mtime, 222222);
}

ls_test(linkstore_proc_fd_spelled_linkat_source)
{
	/* Identity /proc bind: the fd-spelling routes through a bind, so
	 * the resolver never sees the token — the O_PATH backstop must. */
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	write_file(test_ctx, "/run/f", "pf\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/f",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);

	char spell[64];
	snprintf(spell, sizeof spell, "/proc/self/fd/%ld", fd);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, spell,
			   AT_FDCWD, "/run/l2", 0x400 /*AT_SYMLINK_FOLLOW*/,
			   0), 0);
	test_int_eq(close((int)fd), 0);

	struct stat a, b;
	test_int_eq(lstat_guest("/run/f", &a), 0);
	test_int_eq(lstat_guest("/run/l2", &b), 0);
	test_true(S_ISREG(b.st_mode));
	test_true(a.st_ino == b.st_ino);
	test_int_eq((long)a.st_nlink, 3);
	check_content(test_ctx, "/run/l2", "pf\n");
	/* One cluster: the backstop must ADD, never NEW (a NEW would have
	 * renamed the object out of link/, dangling the others). */
	test_int_eq(store_link_entries(), 2);
}

ls_test(linkstore_empty_path_linkat_object_fd_adds)
{
	write_file(test_ctx, "/run/f", "ea\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/f",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);

	/* AT_EMPTY_PATH from an open object fd: pre-detected as
	 * store-resident (BEFORE any host attempt) → ADD. */
	test_int_eq(th_sys(TAWC_SYS_linkat, fd, "",
			   AT_FDCWD, "/run/l3", AT_EMPTY_PATH, 0), 0);
	test_int_eq(close((int)fd), 0);

	struct stat st;
	test_int_eq(lstat_guest("/run/l3", &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq((long)st.st_nlink, 3);
	check_content(test_ctx, "/run/l3", "ea\n");
	test_int_eq(store_link_entries(), 2);
}

ls_test(linkstore_empty_path_linkat_named_source_news)
{
	write_file(test_ctx, "/run/g", "en\n");
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/g",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);

	/* Named in-view source: emulate NEW via the fd's host path. */
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, fd, "",
			   AT_FDCWD, "/run/g2", AT_EMPTY_PATH, 0), 0);
	tawcroot_test_raw_hook = NULL;

	struct stat a, b;
	test_int_eq(lstat_guest("/run/g", &a), 0);
	test_int_eq(lstat_guest("/run/g2", &b), 0);
	test_true(S_ISREG(a.st_mode) && S_ISREG(b.st_mode));
	test_true(a.st_ino == b.st_ino);
	test_int_eq((long)a.st_nlink, 2);

	/* The still-open fd references the SAME inode post-NEW (the
	 * rename preserved it): writes land in both names. */
	long wfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/g",
			  O_WRONLY | O_TRUNC, 0, 0, 0);
	test_true(wfd >= 0);
	test_true(write((int)wfd, "post\n", 5) == 5);
	test_int_eq(close((int)wfd), 0);
	check_content(test_ctx, "/run/g2", "post\n");
	struct stat fst;
	test_int_eq(th_sys(TAWC_SYS_fstat, fd, &fst, 0, 0, 0, 0), 0);
	test_true(fst.st_ino == a.st_ino);
	test_int_eq(close((int)fd), 0);
}

ls_test(linkstore_empty_path_linkat_memfd_exdev)
{
	/* A nameless source (memfd: nlink 0) is a deliberate EXDEV until
	 * the tmp/ stage lands. Raw syscall: bionic doesn't declare
	 * memfd_create at our API level. */
	int mfd = (int)syscall(TAWC_SYS_memfd_create, "tawc-test", 0);
	test_true(mfd >= 0);
	test_true(write(mfd, "m\n", 2) == 2);
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, mfd, "",
			   AT_FDCWD, "/run/m", AT_EMPTY_PATH, 0),
		    TAWC_EXDEV);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(close(mfd), 0);

	struct stat st;
	test_int_eq(lstat_guest("/run/m", &st), TAWC_ENOENT);
}

ls_test(linkstore_latent_session_upgrades_on_token_read)
{
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_LATENT);

	write_file(test_ctx, "/run/f", "lat\n");

	/* "Another process" mints the very first link (and the store):
	 * fork so THIS process's linkstore state stays LATENT — the
	 * classic shape is a shell whose `ln` child creates the store,
	 * then the shell itself reads the new name. */
	mint_pair_in_sibling(test_ctx, "/run/f", "/run/l1");

	/* First token ENCOUNTER upgrades in place: reads work without a
	 * mutation or restart. */
	check_content(test_ctx, "/run/l1", "lat\n");
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_READY);
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq((long)st.st_nlink, 2);
}

/* A LATENT process must treat a sibling-minted name as emulated on
 * every NOFOLLOW surface, not just after a FOLLOW access upgraded it. */
test(linkstore_latent_nofollow_surfaces)
{
	for (int op = 0; op < 6; op++) {
		th_view v;
		th_setup(&v, "ls-latnf");
		store_setup(&v);
		write_file(test_ctx, "/run/f", "lnf\n");
		write_file(test_ctx, "/run/new", "new\n");
		mint_pair_in_sibling(test_ctx, "/run/f", "/run/l1");

		struct stat st;
		char lnk[64];
		long dfd, n;
		unsigned char buf[4096];
		switch (op) {
		case 0:
			test_int_eq(lstat_guest("/run/l1", &st), 0);
			test_true(S_ISREG(st.st_mode));
			test_int_eq((long)st.st_nlink, 2);
			break;
		case 1:
			test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD,
					   "/run/l1", lnk, sizeof lnk, 0, 0),
				    TAWC_EINVAL);
			break;
		case 2:  /* counted DEL */
			test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD,
					   "/run/l1", 0, 0, 0, 0), 0);
			break;
		case 3:  /* counted CLOBBER */
			test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD,
					   "/run/new", AT_FDCWD, "/run/l1",
					   0, 0), 0);
			break;
		case 4:
			dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/l1",
				     O_PATH | O_NOFOLLOW, 0, 0, 0);
			test_true(dfd >= 0);
			test_int_eq(th_sys(TAWC_SYS_fstat, dfd, &st,
					   0, 0, 0, 0), 0);
			test_true(S_ISREG(st.st_mode));
			test_int_eq(close((int)dfd), 0);
			break;
		case 5:
			dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
				     O_RDONLY | O_DIRECTORY, 0, 0, 0);
			test_true(dfd >= 0);
			n = th_sys(TAWC_SYS_getdents64, dfd, buf, sizeof buf,
				   0, 0, 0);
			test_int_eq(close((int)dfd), 0);
			test_int_eq(th_dirent_type(buf, n, "l1", 0),
				    DT_UNKNOWN);
			break;
		}
		test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_READY);
		if (op == 2 || op == 3) {
			test_int_eq(lstat_guest("/run/f", &st), 0);
			test_int_eq((long)st.st_nlink, 1);
		}

		store_teardown();
		th_teardown(&v);
	}
}

/* l*xattr on an emulated name acts on the shared object, like utimensat
 * and fchownat — not on the token symlink (user.* there is EPERM). */
ls_test(linkstore_lxattr_hits_object)
{
	write_file(test_ctx, "/run/f", "x\n");
	write_file(test_ctx, "/run/probe", "p\n");
	long probe = th_sys(TAWC_SYS_setxattr, "/run/probe", "user.k", "v", 1,
			    0, 0);
	if (probe == 0) {  /* the fs carries user xattrs */
		make_pair(test_ctx, "/run/f", "/run/l1");
		test_int_eq(th_sys(TAWC_SYS_lsetxattr, "/run/l1", "user.k",
				   "w", 1, 0, 0), 0);
		char val[8] = {0};
		test_int_eq(th_sys(TAWC_SYS_lgetxattr, "/run/f", "user.k",
				   val, sizeof val, 0, 0), 1);
		test_int_eq(val[0], 'w');
		char names[256];  /* security.selinux may be listed too */
		test_true(th_sys(TAWC_SYS_llistxattr, "/run/f", names,
				 sizeof names, 0, 0, 0) > 0);
		test_int_eq(th_sys(TAWC_SYS_lremovexattr, "/run/l1", "user.k",
				   0, 0, 0, 0), 0);
	}
	/* Root: the directory itself, not the /proc magic link. */
	char list[256];
	long rv = th_sys(TAWC_SYS_llistxattr, "/", list, sizeof list,
			 0, 0, 0);
	test_true(rv >= 0 || rv == TAWC_EOPNOTSUPP);
	test_int_eq(th_sys(TAWC_SYS_llistxattr, "/", list, sizeof list,
			   0, 0, 0),
		    th_sys(TAWC_SYS_listxattr, "/", list, sizeof list,
			   0, 0, 0));
}

/* The store path is canonical from configure on, LATENT included:
 * no later open may rewrite it under lock-free readers. */
ls_test(linkstore_store_path_canonical_at_configure)
{
	char want[4400];
	snprintf(want, sizeof want, "%s", g_store);

	char alias[4400];
	snprintf(alias, sizeof alias, "%s-alias", v->root);
	char *slash = strrchr(want, '/');
	*slash = 0;
	test_int_eq(symlink(want, alias), 0);
	*slash = '/';
	char spelled[4500];
	snprintf(spelled, sizeof spelled, "%s%s", alias, slash);

	tawcroot_linkstore_configure(spelled);
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_LATENT);
	test_str_eq(tawcroot_store_host_path, want);
	test_int_eq((long)tawcroot_store_host_path_len, (long)strlen(want));

	/* A store-resident fd is still recognised once created. */
	write_file(test_ctx, "/run/f", "c\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	tawcroot_linkstore_configure(spelled);
	test_str_eq(tawcroot_store_host_path, want);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/f", O_RDONLY,
			 0, 0, 0);
	test_true(fd >= 0);
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstat, fd, &st, 0, 0, 0, 0), 0);
	test_int_eq((long)st.st_nlink, 2);
	test_int_eq(close((int)fd), 0);

	/* Neither the store nor its parent exists yet: the deepest
	 * existing ancestor is canonicalised, the tail kept. */
	char deep[4600], deep_want[4600];
	snprintf(deep, sizeof deep, "%s/m1//m2/store", alias);
	*slash = 0;  /* alias names want's parent */
	snprintf(deep_want, sizeof deep_want, "%s/m1/m2/store", want);
	*slash = '/';
	tawcroot_linkstore_configure(deep);
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_LATENT);
	test_str_eq(tawcroot_store_host_path, deep_want);

	test_int_eq(unlink(alias), 0);
}

ls_test(linkstore_latent_linkat_of_token_name_adds)
{
	write_file(test_ctx, "/run/f", "ll\n");

	/* Sibling process mints the store + first cluster; this process
	 * stays LATENT. */
	mint_pair_in_sibling(test_ctx, "/run/f", "/run/l1");

	/* link(2) of the existing emulated name from the LATENT process
	 * must ADD to the same cluster — treating it as a plain symlink
	 * source would hardlink the token symlink itself (phantom
	 * referrer) or nest a token object (both names ENOENT). */
	make_pair(test_ctx, "/run/l1", "/run/l2");
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_READY);

	struct stat a, b;
	test_int_eq(lstat_guest("/run/f", &a), 0);
	test_int_eq(lstat_guest("/run/l2", &b), 0);
	test_true(S_ISREG(b.st_mode));
	test_true(a.st_ino == b.st_ino);
	test_int_eq((long)a.st_nlink, 3);
	check_content(test_ctx, "/run/l2", "ll\n");
	/* One cluster: object + sidecar, no nested token object. */
	test_int_eq(store_link_entries(), 2);
}

/* ------------------------------------------------------------------ */
/* v1 fallback (no store configured)                                   */

test(linkstore_v1_fallback_publish_pattern)
{
	th_view v;
	th_setup(&v, "l2s-pub");

	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/run/published", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;

	/* The real file must land at the destination; the source becomes
	 * a guest-absolute symlink to it. */
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/published",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_true(S_ISREG(st.st_mode));
	char lnk[64] = {0};
	test_true(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/etc/probe",
			 lnk, sizeof lnk - 1, 0, 0) > 0);
	test_str_eq(lnk, "/run/published");

	/* Publish idiom (git object finalize): unlink the source; the
	 * data must survive at the destination. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/etc/probe",
			   0, 0, 0, 0), 0);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/published",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[32] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-rootfs\n");
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

test(linkstore_v1_fallback_existing_dst_eexist)
{
	th_view v;
	th_setup(&v, "l2s-eexist");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/occupied",
			 O_WRONLY | O_CREAT, 0644, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/run/occupied", 0, 0), TAWC_EEXIST);
	tawcroot_test_raw_hook = NULL;

	/* RENAME_NOREPLACE refused the clobber — source untouched. */
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_true(S_ISREG(st.st_mode));

	th_teardown(&v);
}

test(linkstore_v1_fallback_directory_source_stays_eperm)
{
	th_view v;
	th_setup(&v, "l2s-dir");

	/* A directory source is the kernel's own EPERM for link(2); the
	 * fallback must not rename the directory away. */
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/etc/sub",
			   AT_FDCWD, "/run/sub-link", 0, 0), TAWC_EPERM);
	tawcroot_test_raw_hook = NULL;

	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/sub",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_true(S_ISDIR(st.st_mode));
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/sub-link",
			   &st, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

/* Fail linkat AND the fallback's symlinkat: the rename must roll back
 * so a failed link leaves the tree unchanged. */
static bool fail_link_and_symlink_hook(long nr, const long args[6],
				       long *ret)
{
	(void)args;
	if (nr == TAWC_SYS_linkat)    { *ret = TAWC_EPERM;  return true; }
	if (nr == TAWC_SYS_symlinkat) { *ret = TAWC_EACCES; return true; }
	return false;
}

test(linkstore_v1_fallback_symlink_failure_rolls_back)
{
	th_view v;
	th_setup(&v, "l2s-undo");

	tawcroot_test_raw_hook = fail_link_and_symlink_hook;
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/run/published", 0, 0), TAWC_EPERM);
	tawcroot_test_raw_hook = NULL;

	/* Source is a regular file again; nothing at the destination. */
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/published",
			   &st, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

/* Cross-device rename during the fallback surfaces as EXDEV — the
 * same errno a real cross-device link(2) yields. */
static bool fail_link_rename_exdev_hook(long nr, const long args[6],
					long *ret)
{
	(void)args;
	if (nr == TAWC_SYS_linkat)    { *ret = TAWC_EPERM; return true; }
	if (nr == TAWC_SYS_renameat2) { *ret = TAWC_EXDEV; return true; }
	return false;
}

test(linkstore_v1_fallback_cross_device_exdev)
{
	th_view v;
	th_setup(&v, "l2s-exdev");

	tawcroot_test_raw_hook = fail_link_rename_exdev_hook;
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/run/published", 0, 0), TAWC_EXDEV);
	tawcroot_test_raw_hook = NULL;

	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_true(S_ISREG(st.st_mode));

	th_teardown(&v);
}

test(linkstore_v1_fallback_bind_dst_symlink_target)
{
	th_view v;
	th_setup(&v, "ls-v1bind");
	/* No store configured: pure v1 fallback territory. */
	(void)th_add_bind(&v, "/usr/share/tawc");

	write_file(test_ctx, "/run/f", "v1b\n");
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/usr/share/tawc/copy", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;

	/* The back-symlink must carry the GUEST-absolute destination —
	 * "/" + suffix was bind-RELATIVE for a bind dst ("/copy"), and
	 * the original name dangled forever. */
	char lnk[128] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/run/f",
			lnk, sizeof lnk, 0, 0);
	test_true(n > 0);
	test_str_eq(lnk, "/usr/share/tawc/copy");
	check_content(test_ctx, "/run/f", "v1b\n");
	check_content(test_ctx, "/usr/share/tawc/copy", "v1b\n");

	th_teardown(&v);
}

ls_test(linkstore_bind_operands_degrade)
{
	(void)th_add_bind(v, "/usr/share/tawc");

	/* NEW with a bind destination: v1, never a token symlink in the
	 * bind (the resolver skips binds — the data would be marooned). */
	write_file(test_ctx, "/run/f", "bo\n");
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/usr/share/tawc/b", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;
	check_content(test_ctx, "/run/f", "bo\n");
	check_content(test_ctx, "/usr/share/tawc/b", "bo\n");
	test_true(store_link_entries() <= 0);  /* no cluster minted */

	/* ADD (emulated source) with a bind destination: EXDEV — tools
	 * fall back to copy; a token name in the bind would be a dead
	 * name. */
	write_file(test_ctx, "/run/g", "g\n");
	make_pair(test_ctx, "/run/g", "/run/g2");
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/g2",
			   AT_FDCWD, "/usr/share/tawc/c", 0, 0), TAWC_EXDEV);
	struct stat st;
	test_int_eq(lstat_guest("/run/g", &st), 0);
	test_int_eq((long)st.st_nlink, 2);
}

/* EPERM host linkat; EMFILE every sidecar open with accmode
 * `g_cnt_fail_acc`. */
static int g_cnt_fail_acc;
static bool emfile_cnt_hook(long nr, const long args[6], long *ret)
{
	if (nr == TAWC_SYS_linkat) { *ret = TAWC_EPERM; return true; }
	if (nr == TAWC_SYS_openat) {
		const char *p = (const char *)args[1];
		size_t l = p ? strlen(p) : 0;
		if (l > 4 && strcmp(p + l - 4, ".cnt") == 0 &&
		    (args[2] & O_ACCMODE) == g_cnt_fail_acc) {
			*ret = TAWC_EMFILE;
			return true;
		}
	}
	return false;
}

/* ADD that cannot read or write the count must FAIL, not publish:
 * count 2 with 3 live names deletes the object under a live name two
 * unlinks later. */
test(linkstore_add_fails_when_count_cannot_land)
{
	static const int acc[] = { O_RDONLY, O_WRONLY };
	for (int i = 0; i < 2; i++) {
		th_view v;
		th_setup(&v, "ls-cntfail");
		store_setup(&v);

		write_file(test_ctx, "/run/f", "cf\n");
		make_pair(test_ctx, "/run/f", "/run/l1");

		g_cnt_fail_acc = acc[i];
		tawcroot_test_raw_hook = emfile_cnt_hook;
		test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
				   AT_FDCWD, "/run/l3", 0, 0), TAWC_EMFILE);
		tawcroot_test_raw_hook = NULL;

		struct stat st;
		test_int_eq(lstat_guest("/run/l3", &st), TAWC_ENOENT);
		test_int_eq(lstat_guest("/run/f", &st), 0);
		test_int_eq((long)st.st_nlink, 2);

		/* Store healthy afterwards: the same ADD succeeds. */
		make_pair(test_ctx, "/run/f", "/run/l3");
		test_int_eq(lstat_guest("/run/l3", &st), 0);
		test_int_eq((long)st.st_nlink, 3);

		store_teardown();
		th_teardown(&v);
	}
}

/* NEW over a stale sidecar (recycled inode) whose count write fails
 * must roll back: the stale 1 would delete the object on the first
 * unlink. */
ls_test(linkstore_new_fails_when_count_cannot_land)
{
	write_file(test_ctx, "/run/g", "g\n");
	make_pair(test_ctx, "/run/g", "/run/g2");  /* creates the store */

	write_file(test_ctx, "/run/f", "nc\n");
	char host[4400];
	snprintf(host, sizeof host, "%s/run/f", v->root);
	struct stat hst;
	test_int_eq(stat(host, &hst), 0);
	char cnt[4700];
	snprintf(cnt, sizeof cnt, "%s/link/%lu.cnt", g_store,
		 (unsigned long)hst.st_ino);
	test_true(rh_write_text(cnt, "0000000001\n"));

	g_cnt_fail_acc = O_WRONLY;
	tawcroot_test_raw_hook = emfile_cnt_hook;
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
			   AT_FDCWD, "/run/l1", 0, 0), TAWC_EMFILE);
	tawcroot_test_raw_hook = NULL;

	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), TAWC_ENOENT);
	test_int_eq(lstat(host, &st), 0);
	test_true(S_ISREG(st.st_mode));
	check_content(test_ctx, "/run/f", "nc\n");

	/* Healthy retry: count 2, one unlink keeps the data. */
	make_pair(test_ctx, "/run/f", "/run/l1");
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1",
			   0, 0, 0, 0), 0);
	check_content(test_ctx, "/run/f", "nc\n");
}

/* Simulate a lock-free rename racing DEL: swap a DIRECTORY over the
 * name between the handler's probe and the park (the park happens
 * under the lock, so the hook fires the swap on the lock fcntl). */
static char g_swap_name[4700];
static char g_swap_aside[4700];
static int  g_swapped;
static bool dirswap_on_lock_hook(long nr, const long args[6], long *ret)
{
	(void)args; (void)ret;
	if (nr == TAWC_SYS_fcntl && args[1] == 7 /*F_SETLKW*/ &&
	    !g_swapped) {
		g_swapped = 1;
		(void)rename(g_swap_name, g_swap_aside);
		(void)mkdir(g_swap_name, 0755);
	}
	return false;
}

ls_test(linkstore_unlink_racing_dir_swap_returns_eisdir)
{
	write_file(test_ctx, "/run/f", "ds\n");
	make_pair(test_ctx, "/run/f", "/run/l1");

	snprintf(g_swap_name, sizeof g_swap_name, "%s/run/l1", v->root);
	snprintf(g_swap_aside, sizeof g_swap_aside, "%s/run/l1.aside", v->root);
	g_swapped = 0;
	tawcroot_test_raw_hook = dirswap_on_lock_hook;
	/* The kernel's unlink of a directory is EISDIR and leaves it
	 * intact; it must not vanish into work/. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1",
			   0, 0, 0, 0), TAWC_EISDIR);
	tawcroot_test_raw_hook = NULL;

	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), 0);
	test_true(S_ISDIR(st.st_mode));
	/* The moved token name still references the cluster; no
	 * decrement happened. */
	test_int_eq(lstat_guest("/run/l1.aside", &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq((long)st.st_nlink, 2);
	/* Nothing stranded in work/. */
	char wp[4400];
	snprintf(wp, sizeof wp, "%s/work", g_store);
	test_int_eq(rh_count_dir_entries(wp), 0);
}

ls_test(linkstore_store_open_reserve_failure_leaks_no_fds)
{
	write_file(test_ctx, "/run/f", "rf\n");

	/* Force every tawcroot_fd_reserve to fail (table "full"): the
	 * first mutation's store_open must close all four dirfds it
	 * opened — the inverted cleanup gates leaked them into guest-
	 * reachable numbers. th_teardown's fd-leak check is the assert.
	 * Every slot must hold a live-looking fd (>= the base); a slot
	 * below it reads as free and would be claimed. */
	size_t saved = tawcroot_n_reserved_fds;
	for (size_t i = saved; i < TAWCROOT_MAX_RESERVED_FDS; i++)
		tawcroot_reserved_fds[i] = TAWCROOT_RESERVED_FD_BASE;
	tawcroot_n_reserved_fds = TAWCROOT_MAX_RESERVED_FDS;
	install_eperm_linkat();
	long rv = th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f",
			 AT_FDCWD, "/run/l1", 0, 0);
	tawcroot_test_raw_hook = NULL;
	tawcroot_n_reserved_fds = saved;

	/* Store creation failed → v1 fallback kept the link working. */
	test_int_eq(rv, 0);
	check_content(test_ctx, "/run/l1", "rf\n");
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_OFF);
}

/* ------------------------------------------------------------------ */
/* Linkable O_TMPFILE objects (tmp/) + publish                        */

#ifndef O_TMPFILE
# define O_TMPFILE (020000000 | O_DIRECTORY)
#endif

static int store_tmp_entries(void)
{
	char p[4400];
	snprintf(p, sizeof p, "%s/tmp", g_store);
	return rh_count_dir_entries(p);
}

ls_test(linkstore_tmpfile_excl_passthrough)
{
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	/* O_EXCL = "will never link": pure passthrough, nlink 0 exact. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			 O_TMPFILE | O_EXCL | O_RDWR, 0600, 0, 0);
	test_true(fd >= 0);
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstat, fd, &st, 0, 0, 0, 0), 0);
	test_int_eq((long)st.st_nlink, 0);
	/* No store entry was created (the store may not even exist). */
	test_true(store_tmp_entries() <= 0);

	/* The magic-link publish spelling fails. Where the host kernel
	 * gets to judge the linkat (host / rooted device), it's the real
	 * thing's ENOENT (nlink 0, not linkable). Where SELinux denies
	 * link outright (unrooted device shell), the denial fires before
	 * the nlink check, emulation engages, and the source is nameless
	 * → the documented anonymous-source EXDEV. Both are honest
	 * "cannot publish" errors; accept either. */
	char spell[64];
	snprintf(spell, sizeof spell, "/proc/self/fd/%ld", fd);
	long prv = th_sys(TAWC_SYS_linkat, AT_FDCWD, spell,
			  AT_FDCWD, "/run/out", 0x400, 0);
	test_true(prv == TAWC_ENOENT || prv == TAWC_EXDEV);
	/* AT_EMPTY_PATH lands on the documented anonymous-source EXDEV. */
	test_int_eq(th_sys(TAWC_SYS_linkat, fd, "",
			   AT_FDCWD, "/run/out", AT_EMPTY_PATH, 0),
		    TAWC_EXDEV);
	/* Whichever way the publishes failed, they must not have planted
	 * anything at the destination. */
	struct stat ost;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/out",
			   &ost, AT_SYMLINK_NOFOLLOW, 0, 0), TAWC_ENOENT);
	test_int_eq(close((int)fd), 0);
}

ls_test(linkstore_tmpfile_publish)
{
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			 O_TMPFILE | O_RDWR, 0600, 0, 0);
	test_true(fd >= 0);
	test_true(write((int)fd, "pub\n", 4) == 4);
	test_int_eq(store_tmp_entries(), 1);

	/* Publish onto an existing name: linkat's EEXIST, temp intact. */
	write_file(test_ctx, "/run/existing", "x\n");
	test_int_eq(th_sys(TAWC_SYS_linkat, fd, "",
			   AT_FDCWD, "/run/existing", AT_EMPTY_PATH, 0),
		    TAWC_EEXIST);
	test_int_eq(store_tmp_entries(), 1);

	/* Publish (AT_EMPTY_PATH spelling). */
	test_int_eq(th_sys(TAWC_SYS_linkat, fd, "",
			   AT_FDCWD, "/run/out", AT_EMPTY_PATH, 0), 0);
	test_int_eq(store_tmp_entries(), 0);
	check_content(test_ctx, "/run/out", "pub\n");
	struct stat st;
	test_int_eq(lstat_guest("/run/out", &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq((long)st.st_nlink, 1);

	/* The still-open fd references the same inode at its new home:
	 * post-publish writes land at the destination (copy-based
	 * emulation gets this wrong). */
	test_true(write((int)fd, "more\n", 5) == 5);
	check_content(test_ctx, "/run/out", "pub\nmore\n");

	/* A second link AFTER publish sees a named in-view source →
	 * normal emulation (NEW). */
	install_eperm_linkat();
	test_int_eq(th_sys(TAWC_SYS_linkat, fd, "",
			   AT_FDCWD, "/run/out2", AT_EMPTY_PATH, 0), 0);
	tawcroot_test_raw_hook = NULL;
	struct stat a, b;
	test_int_eq(lstat_guest("/run/out", &a), 0);
	test_int_eq(lstat_guest("/run/out2", &b), 0);
	test_true(a.st_ino == b.st_ino);
	test_int_eq((long)a.st_nlink, 2);
	test_int_eq(close((int)fd), 0);
}

ls_test(linkstore_tmpfile_publish_magic_link_spelling)
{
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			 O_TMPFILE | O_WRONLY, 0600, 0, 0);
	test_true(fd >= 0);
	test_true(write((int)fd, "mag\n", 4) == 4);

	char spell[64];
	snprintf(spell, sizeof spell, "/proc/self/fd/%ld", fd);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, spell,
			   AT_FDCWD, "/run/out", 0x400, 0), 0);
	test_int_eq(close((int)fd), 0);
	test_int_eq(store_tmp_entries(), 0);
	check_content(test_ctx, "/run/out", "mag\n");
}

ls_test(linkstore_tmpfile_open_error_shape)
{
	/* Kernel contract: O_TMPFILE needs write access... */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			   O_TMPFILE | O_RDONLY, 0600, 0, 0), TAWC_EINVAL);
	/* ...an existing directory operand... */
	write_file(test_ctx, "/run/f", "x\n");
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/f",
			   O_TMPFILE | O_RDWR, 0600, 0, 0), TAWC_ENOTDIR);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/nope",
			   O_TMPFILE | O_RDWR, 0600, 0, 0), TAWC_ENOENT);
	/* No stray store entries from the failures. */
	test_true(store_tmp_entries() <= 0);
}

ls_test(linkstore_tmpfile_sweep_age_gated)
{
	/* A stray from a "previous session": entry aged out. */
	long stray = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			    O_TMPFILE | O_RDWR, 0600, 0, 0);
	test_true(stray >= 0);
	test_int_eq(close((int)stray), 0);
	{
		char tp[4400];
		snprintf(tp, sizeof tp, "%s/tmp", g_store);
		DIR *d = opendir(tp);
		test_nonnull(d);
		struct dirent *e;
		while ((e = readdir(d))) {
			if (e->d_name[0] == '.') continue;
			char ep[4500];
			snprintf(ep, sizeof ep, "%s/%s", tp, e->d_name);
			struct timespec old[2] = { { 1000, 0 }, { 1000, 0 } };
			test_int_eq(utimensat(AT_FDCWD, ep, old, 0), 0);
		}
		closedir(d);
	}

	/* A live temp (fresh mtime) must survive the sweep. */
	long live = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run",
			   O_TMPFILE | O_RDWR, 0600, 0, 0);
	test_true(live >= 0);
	test_int_eq(store_tmp_entries(), 2);

	tawcroot_linkstore_tmp_sweep();
	test_int_eq(store_tmp_entries(), 1);

	/* The survivor is the live one: its publish still works. */
	test_int_eq(th_sys(TAWC_SYS_linkat, live, "",
			   AT_FDCWD, "/run/kept", AT_EMPTY_PATH, 0), 0);
	test_int_eq(close((int)live), 0);
}
/* ------------------------------------------------------------------ */
/* Probe cost                                                          */

/* Real syscalls issued, usercopy (gettid + process_vm_*) aside. */
static int g_raw_calls;
static bool count_raw_hook(long nr, const long args[6], long *ret)
{
	(void)args; (void)ret;
	if (nr != SYS_gettid && nr != SYS_process_vm_readv &&
	    nr != SYS_process_vm_writev)
		g_raw_calls++;
	return false;
}

static int raw_calls_of(TestCtx *test_ctx, long nr, long a, long b, long c,
			long d, long e)
{
	g_raw_calls = 0;
	tawcroot_test_raw_hook = count_raw_hook;
	long rv = th_sys(nr, a, b, c, d, e, 0);
	tawcroot_test_raw_hook = NULL;
	test_true(rv >= 0);
	return g_raw_calls;
}

/* A LATENT process learns of a sibling's store from what it reads, so
 * only reads that can meet a token probe: a listing without a symlink
 * costs its getdents alone; a symlink leaf one readlinkat. */
ls_test(linkstore_latent_probe_cost)
{
	char buf[4096];
	struct stat st;
	write_file(test_ctx, "/run/f", "x\n");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "f", AT_FDCWD, "/run/sl", 0, 0,
			   0), 0);
	int rfd = open(v->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	char etc[4400];
	snprintf(etc, sizeof etc, "%s/etc", v->root);
	int efd = open(etc, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	test_true(rfd >= 0 && efd >= 0);
	test_int_eq(raw_calls_of(test_ctx, TAWC_SYS_getdents64, efd, (long)buf,
				 sizeof buf, 0, 0), 1);
	/* "/" holds the lib symlink: readlink of the dirfd, store probe. */
	test_int_eq(raw_calls_of(test_ctx, TAWC_SYS_getdents64, rfd, (long)buf,
				 sizeof buf, 0, 0), 3);
	/* Walk "run", the stat, the leaf token check. */
	test_int_eq(raw_calls_of(test_ctx, TAWC_SYS_fstatat, AT_FDCWD,
				 (long)"/run/sl", (long)&st, AT_SYMLINK_NOFOLLOW,
				 0), 3);
	test_int_eq(raw_calls_of(test_ctx, TAWC_SYS_unlinkat, AT_FDCWD,
				 (long)"/run/sl", 0, 0, 0), 3);
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_LATENT);
	close(rfd);
	close(efd);
}

/* A guest signal handler re-entering the upgrade on the thread that is
 * mid-upgrade must not self-deadlock on the store mutex. */
static int g_nested_rv = 99;
static bool nested_upgrade_hook(long nr, const long args[6], long *ret)
{
	(void)ret;
	if (nr == TAWC_SYS_mkdirat && g_nested_rv == 99 &&
	    strcmp((const char *)args[1], g_store) == 0)
		g_nested_rv = tawcroot_linkstore_latent_upgrade();
	return false;
}

ls_test(linkstore_latent_upgrade_reentry_is_bounded)
{
	write_file(test_ctx, "/run/f", "x\n");
	mint_pair_in_sibling(test_ctx, "/run/f", "/run/l");
	g_nested_rv = 99;
	tawcroot_test_raw_hook = nested_upgrade_hook;
	int fd = tawcroot_linkstore_latent_upgrade();
	tawcroot_test_raw_hook = NULL;
	test_int_eq(g_nested_rv, -1);
	test_true(fd >= 0);
	test_int_eq(tawcroot_linkstore_state(), TAWCROOT_STORE_READY);
}

/* ------------------------------------------------------------------ */
/* Rescue re-runs over half-done mutations                             */

/* The rescue wrapper (rescue.c) re-runs a handler that returned EACCES
 * at fake root, so every multi-step mutation must roll back before
 * returning it. Each test fails one rename step EACCES, once, and
 * checks that the re-run lands exactly one link op. */
static const char *g_inj_old, *g_inj_new;
static int g_inj_hits;

static bool ends_with(const char *s, const char *suf)
{
	size_t n = strlen(s), m = strlen(suf);
	return n >= m && strcmp(s + n - m, suf) == 0;
}

static bool eacces_rename_once_hook(long nr, const long args[6], long *ret)
{
	if (nr == TAWC_SYS_linkat) { *ret = TAWC_EPERM; return true; }
	if (nr != TAWC_SYS_renameat2 || g_inj_hits) return false;
	if (!ends_with((const char *)args[1], g_inj_old) ||
	    !ends_with((const char *)args[3], g_inj_new))
		return false;
	g_inj_hits++;
	*ret = TAWC_EACCES;
	return true;
}

static void inject_rename_eacces(const char *old_suffix,
				 const char *new_suffix)
{
	g_inj_old = old_suffix;
	g_inj_new = new_suffix;
	g_inj_hits = 0;
	tawcroot_test_raw_hook = eacces_rename_once_hook;
}

/* No staged names, no journal, `entries` in link/ (objects + counts). */
static void check_store_quiet(TestCtx *test_ctx, int entries)
{
	char p[4400];
	snprintf(p, sizeof p, "%s/work", g_store);
	test_int_eq(rh_count_dir_entries(p), 0);
	snprintf(p, sizeof p, "%s/intent", g_store);
	test_int_eq(access(p, F_OK), -1);
	test_int_eq(store_link_entries(), entries);
}

static void check_nlink(TestCtx *test_ctx, const char *gpath, long want)
{
	struct stat st;
	test_int_eq(lstat_guest(gpath, &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq((long)st.st_nlink, want);
}

ls_test(linkstore_rescue_rerun_new_dst_publish)
{
	write_file(test_ctx, "/run/f", "x\n");
	inject_rename_eacces(".dst", "run/l1");
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f", AT_FDCWD,
			   "/run/l1", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(g_inj_hits, 1);
	check_nlink(test_ctx, "/run/f", 2);
	check_nlink(test_ctx, "/run/l1", 2);
	check_store_quiet(test_ctx, 2);
}

ls_test(linkstore_rescue_rerun_new_object_rename)
{
	write_file(test_ctx, "/run/f", "x\n");
	inject_rename_eacces("run/f", "");
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f", AT_FDCWD,
			   "/run/l1", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(g_inj_hits, 1);
	check_nlink(test_ctx, "/run/f", 2);
	check_nlink(test_ctx, "/run/l1", 2);
	check_content(test_ctx, "/run/l1", "x\n");
	check_store_quiet(test_ctx, 2);
}

ls_test(linkstore_rescue_rerun_add_publish)
{
	write_file(test_ctx, "/run/f", "x\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	inject_rename_eacces(".add", "run/l2");
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/run/f", AT_FDCWD,
			   "/run/l2", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(g_inj_hits, 1);
	check_nlink(test_ctx, "/run/f", 3);
	check_nlink(test_ctx, "/run/l2", 3);
	check_store_quiet(test_ctx, 2);
}

ls_test(linkstore_rescue_rerun_del_park)
{
	write_file(test_ctx, "/run/f", "x\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	inject_rename_eacces("run/l1", ".del");
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l1", 0, 0, 0,
			   0), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(g_inj_hits, 1);
	check_nlink(test_ctx, "/run/f", 1);
	struct stat st;
	test_int_eq(lstat_guest("/run/l1", &st), TAWC_ENOENT);
	check_store_quiet(test_ctx, 2);
}

ls_test(linkstore_rescue_rerun_clobber)
{
	write_file(test_ctx, "/run/f", "x\n");
	write_file(test_ctx, "/run/g", "g\n");
	make_pair(test_ctx, "/run/f", "/run/l1");
	inject_rename_eacces("run/g", "run/l1");
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/g", AT_FDCWD,
			   "/run/l1", 0, 0), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(g_inj_hits, 1);
	check_nlink(test_ctx, "/run/f", 1);
	check_content(test_ctx, "/run/l1", "g\n");
	check_store_quiet(test_ctx, 2);
}
