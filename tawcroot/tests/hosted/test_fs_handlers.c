/* Hosted tests for the fs handlers (syscalls_fs.c and siblings) against
 * a real tmpdir rootfs; see hosted.h. Errno expectations are the
 * kernel's. */

#include <cleat/test.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <utime.h>
#include <unistd.h>

#include "hosted.h"
#include "../integration/rootfs_helpers.h"

/* No tawc_uapi.h here: it pulls kernel uapi headers that clash with
 * the glibc <fcntl.h> this hosted TU needs. _GNU_SOURCE glibc headers
 * provide every O_ / AT_ / STATX_ constant these tests use. */
#include "errno_neg.h"
#include "path.h"
#include "syscalls_fs.h"
#include "sysnr.h"

/* A pointer that is guaranteed unmapped (below the kernel's minimum
 * mmap address) — the EFAULT probes use it as a wild guest pointer. */
#define WILD_PTR 0x1000L

/* --- openat: translation basics ------------------------------------- */

test(hosted_openat_absolute_translates_into_rootfs)
{
	th_view v;
	th_setup(&v, "fs-open");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[32] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-rootfs\n");
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

test(hosted_openat_missing_file_enoent)
{
	th_view v;
	th_setup(&v, "fs-enoent");

	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/nope",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

test(hosted_openat_dotdot_escape_clamps_at_root)
{
	th_view v;
	th_setup(&v, "fs-clamp");

	/* Clamped to <rootfs>/etc/probe — must read rootfs bytes, not
	 * escape toward the host /etc. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD,
			 "/../../../../etc/probe", O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[32] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-rootfs\n");
	test_int_eq(close((int)fd), 0);

	/* The host file /etc/passwd exists; the view's doesn't. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD,
			   "/etc/../../../etc/passwd", O_RDONLY, 0, 0, 0),
		    TAWC_ENOENT);

	th_teardown(&v);
}

test(hosted_openat_memoized_symlink_routes_through_target)
{
	th_view v;
	th_setup(&v, "fs-memo");

	/* /lib -> usr/lib is memoized at setup; /lib/probe.so must land
	 * on <rootfs>/usr/lib/probe.so. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/lib/probe.so",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[32] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "fake-lib\n");
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

test(hosted_openat_null_and_wild_path_efault)
{
	th_view v;
	th_setup(&v, "fs-efault");

	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, 0L,
			   O_RDONLY, 0, 0, 0), TAWC_EFAULT);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, WILD_PTR,
			   O_RDONLY, 0, 0, 0), TAWC_EFAULT);

	th_teardown(&v);
}

/* --- trailing-slash kernel semantics --------------------------------- */

test(hosted_trailing_slash_on_regular_file_enotdir)
{
	th_view v;
	th_setup(&v, "fs-tslash");

	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe/",
			   O_RDONLY, 0, 0, 0), TAWC_ENOTDIR);

	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe/",
			   &st, 0, 0, 0), TAWC_ENOTDIR);

	/* On a directory a trailing slash is fine. */
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/sub/",
			   &st, 0, 0, 0), 0);
	test_true(S_ISDIR(st.st_mode));

	th_teardown(&v);
}

test(hosted_trailing_slash_missing_leaf_creation)
{
	th_view v;
	th_setup(&v, "fs-tslash2");

	/* O_CREAT with a trailing slash must not create anything. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/new/",
			   O_WRONLY | O_CREAT, 0644, 0, 0), TAWC_EISDIR);
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/new",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), TAWC_ENOENT);

	/* mkdirat with a trailing slash is fine (kernel allows it). */
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/newdir/",
			   0755, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/newdir",
			   &st, 0, 0, 0), 0);
	test_true(S_ISDIR(st.st_mode));

	th_teardown(&v);
}

/* --- fake-root stat decoration --------------------------------------- */

test(hosted_fstatat_decorates_uid_gid_zero)
{
	th_view v;
	th_setup(&v, "fs-stat");

	struct stat st;
	st.st_uid = 99;
	st.st_gid = 99;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe",
			   &st, 0, 0, 0), 0);
	test_int_eq(st.st_uid, 0);
	test_int_eq(st.st_gid, 0);
	test_true(S_ISREG(st.st_mode));

	/* statx decorates the same way. */
	struct statx stx;
	memset(&stx, 0xff, sizeof stx);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/etc/probe",
			   0, STATX_BASIC_STATS, &stx, 0), 0);
	test_int_eq(stx.stx_uid, 0);
	test_int_eq(stx.stx_gid, 0);

	/* Output-buffer EFAULT safety: good path, wild *st. */
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe",
			   WILD_PTR, 0, 0, 0), TAWC_EFAULT);

	th_teardown(&v);
}

#ifndef STATX_MNT_ID
# define STATX_MNT_ID 0x00001000U
#endif
#ifndef STATX_MNT_ID_UNIQUE
# define STATX_MNT_ID_UNIQUE 0x00004000U
#endif

test(hosted_statx_mnt_id_present)
{
	th_view v;
	th_setup(&v, "fs-mntid");

	/* systemd >=260 statx()es with STATX_MNT_ID and hard-fails with
	 * EUNATCH when the result lacks it. Pre-5.8 kernels can't supply
	 * it, so handle_statx synthesizes it from /proc/self/fdinfo. The
	 * guest-visible contract on every kernel: asking for a mount id
	 * yields one. (Value check: no real mount view hands a test
	 * tmpdir mount id 0, and on old-kernel device runs — where this
	 * test rides the emulation — a zero would mean the mask bit was
	 * set without the value being written.) */
	struct statx stx;
	memset(&stx, 0, sizeof stx);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/etc/probe", 0,
			   STATX_BASIC_STATS | STATX_MNT_ID, &stx, 0), 0);
	test_true(stx.stx_mask & (STATX_MNT_ID | STATX_MNT_ID_UNIQUE));
	test_true(stx.stx_mnt_id != 0);

	/* The AT_FDCWD + AT_EMPTY_PATH shape (statx of the cwd): fdinfo
	 * has no entry for the sentinel, so the fill must pin the cwd
	 * itself rather than build /proc/self/fdinfo/-100. */
	memset(&stx, 0, sizeof stx);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "", AT_EMPTY_PATH,
			   STATX_BASIC_STATS | STATX_MNT_ID, &stx, 0), 0);
	test_true(stx.stx_mask & (STATX_MNT_ID | STATX_MNT_ID_UNIQUE));
	test_true(stx.stx_mnt_id != 0);

	th_teardown(&v);
}

test(hosted_shm_statx_mnt_id_present)
{
	th_view v;
	th_setup(&v, "fs-shmmnt");

	/* The /dev/shm intercept synthesizes both statx shapes (memfd
	 * for entries, fully synthetic for the dir). systemd chase()s
	 * into /dev/shm (tmpfiles aging), so both must report a mount
	 * id, and the same one — the dir and its entries live on the
	 * kernel's single internal shm_mnt. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/mntprobe",
			 O_RDWR | O_CREAT, 0600, 0, 0);
	test_true(fd >= 0);

	struct statx dirx, namex;
	memset(&dirx, 0, sizeof dirx);
	memset(&namex, 0, sizeof namex);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/dev/shm", 0,
			   STATX_BASIC_STATS | STATX_MNT_ID, &dirx, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/dev/shm/mntprobe",
			   0, STATX_BASIC_STATS | STATX_MNT_ID, &namex, 0),
		    0);
	test_true(dirx.stx_mask & STATX_MNT_ID);
	test_true(namex.stx_mask & (STATX_MNT_ID | STATX_MNT_ID_UNIQUE));
	/* No !=0 check here: shm_mnt is kernel-internal and its mount id
	 * genuinely can be 0 (observed on the dev host). Equality is the
	 * meaningful property. */
	test_true(dirx.stx_mnt_id == namex.stx_mnt_id);

	test_int_eq(close((int)fd), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD,
			   "/dev/shm/mntprobe", 0, 0, 0, 0), 0);
	th_teardown(&v);
}

test(hosted_statx_mnt_id_fdinfo_parser_matches_kernel)
{
	th_view v;
	th_setup(&v, "fs-mntid2");

	/* Drive the fdinfo fallback directly (a >=5.8 host kernel
	 * supplies STATX_MNT_ID natively, so the emulation never runs
	 * through the handler there): hand the fill a zeroed statx so
	 * its own mask guard can't short-circuit, then check the parsed
	 * value against the kernel's — ground truth wherever the kernel
	 * supports the bit, still a parse/shape check where it doesn't
	 * (old-kernel device runs). */
	int fd = open(v.root, O_PATH | O_CLOEXEC);
	test_true(fd >= 0);

	struct statx got;
	memset(&got, 0, sizeof got);
	tawcroot_statx_fill_mnt_id(fd, NULL, STATX_MNT_ID, &got);
	test_true(got.stx_mask & STATX_MNT_ID);
	test_true(got.stx_mnt_id != 0);

	struct statx want;
	memset(&want, 0, sizeof want);
	if (syscall(TAWC_SYS_statx, fd, "", AT_EMPTY_PATH, STATX_MNT_ID,
		    &want) == 0 &&
	    (want.stx_mask & (STATX_MNT_ID | STATX_MNT_ID_UNIQUE)))
		test_true(got.stx_mnt_id == want.stx_mnt_id);

	test_int_eq(close(fd), 0);
	th_teardown(&v);
}

/* --- statx without kernel statx (pre-4.11, wmww/tawc#30) ------------- */

test(hosted_stat_to_statx_conversion)
{
	struct stat st;
	memset(&st, 0, sizeof st);
	st.st_dev = makedev(0x123, 0x45678);
	st.st_rdev = makedev(0xabc, 0x12);
	st.st_ino = 77;
	st.st_mode = S_IFCHR | 0640;
	st.st_nlink = 3;
	st.st_uid = 1000;
	st.st_gid = 1001;
	st.st_size = 12345;
	st.st_blksize = 4096;
	st.st_blocks = 24;
	st.st_atim.tv_sec = 100; st.st_atim.tv_nsec = 1;
	st.st_mtim.tv_sec = 200; st.st_mtim.tv_nsec = 999999999;
	st.st_ctim.tv_sec = -5;  st.st_ctim.tv_nsec = 3;

	struct statx sx;
	memset(&sx, 0xff, sizeof sx);
	tawcroot_stat_to_statx(&st, &sx);
	test_int_eq(sx.stx_mask, STATX_BASIC_STATS);
	test_int_eq(sx.stx_dev_major, 0x123);
	test_int_eq(sx.stx_dev_minor, 0x45678);
	test_int_eq(sx.stx_rdev_major, 0xabc);
	test_int_eq(sx.stx_rdev_minor, 0x12);
	test_int_eq((long)sx.stx_ino, 77);
	test_int_eq((int)sx.stx_mode, (int)(S_IFCHR | 0640));
	test_int_eq(sx.stx_nlink, 3);
	test_int_eq(sx.stx_uid, 1000);
	test_int_eq(sx.stx_gid, 1001);
	test_int_eq((long)sx.stx_size, 12345);
	test_int_eq(sx.stx_blksize, 4096);
	test_int_eq((long)sx.stx_blocks, 24);
	test_int_eq((long)sx.stx_atime.tv_sec, 100);
	test_int_eq(sx.stx_atime.tv_nsec, 1);
	test_int_eq((long)sx.stx_mtime.tv_sec, 200);
	test_int_eq(sx.stx_mtime.tv_nsec, 999999999);
	test_int_eq((long)sx.stx_ctime.tv_sec, -5);
	test_int_eq(sx.stx_ctime.tv_nsec, 3);
	/* Fields fstatat can't supply stay zero. */
	test_int_eq((long)sx.stx_btime.tv_sec, 0);
	test_int_eq((long)sx.stx_attributes, 0);
	test_int_eq((long)sx.stx_mnt_id, 0);
}

static int statx_calls;
static bool statx_enosys_hook(long nr, const long args[6], long *ret)
{
	(void)args;
	if (nr != TAWC_SYS_statx) return false;
	statx_calls++;
	*ret = TAWC_ENOSYS;
	return true;
}

test(hosted_statx_enosys_falls_back_to_fstatat)
{
	th_view v;
	th_setup(&v, "fs-nostatx");

	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe",
			   &st, 0, 0, 0), 0);

	statx_calls = 0;
	tawcroot_test_raw_hook = statx_enosys_hook;

	struct statx sx;
	memset(&sx, 0xff, sizeof sx);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/etc/probe", 0,
			   STATX_BASIC_STATS | STATX_MNT_ID | STATX_BTIME,
			   &sx, 0), 0);
	test_int_eq(tawcroot_no_statx, 1);
	test_true((sx.stx_mask & STATX_BASIC_STATS) == STATX_BASIC_STATS);
	test_false(sx.stx_mask & STATX_BTIME);
	test_true(sx.stx_mask & STATX_MNT_ID);
	test_true(sx.stx_mnt_id != 0);
	test_int_eq((long)sx.stx_ino, (long)st.st_ino);
	test_int_eq((long)sx.stx_size, (long)st.st_size);
	test_int_eq(sx.stx_uid, 0);

	/* The latch skips the raw statx from then on. */
	int seen = statx_calls;
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/lib",
			   AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, &sx, 0),
		    0);
	test_true(S_ISLNK(sx.stx_mode));
	test_int_eq(statx_calls, seen);

	/* Kernel-shaped errors survive the fallback. */
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/etc/missing", 0,
			   STATX_BASIC_STATS, &sx, 0), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/etc/probe",
			   AT_STATX_SYNC_TYPE, STATX_BASIC_STATS, &sx, 0),
		    TAWC_EINVAL);
	test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, "/etc/probe",
			   AT_REMOVEDIR, STATX_BASIC_STATS, &sx, 0),
		    TAWC_EINVAL);

	/* AT_EMPTY_PATH on an fd. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(th_sys(TAWC_SYS_statx, fd, "", AT_EMPTY_PATH,
			   STATX_BASIC_STATS, &sx, 0), 0);
	test_int_eq((long)sx.stx_ino, (long)st.st_ino);
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

/* --- write-side ops: create, rename, unlink --------------------------- */

test(hosted_create_rename_unlink_cycle)
{
	th_view v;
	th_setup(&v, "fs-cycle");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/a",
			 O_WRONLY | O_CREAT | O_EXCL, 0644, 0, 0);
	test_true(fd >= 0);
	test_true(write((int)fd, "x", 1) == 1);
	test_int_eq(close((int)fd), 0);

	/* Create must have landed inside the rootfs tree. */
	char host[4200];
	snprintf(host, sizeof host, "%s/run/a", v.root);
	struct stat st;
	test_int_eq(stat(host, &st), 0);

	/* O_EXCL on the now-existing leaf: EEXIST. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/a",
			   O_WRONLY | O_CREAT | O_EXCL, 0644, 0, 0),
		    TAWC_EEXIST);

	/* renameat2 within the view. */
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/run/a",
			   AT_FDCWD, "/run/b", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/a",
			   &st, 0, 0, 0), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/b",
			   &st, 0, 0, 0), 0);

	/* unlinkat the destination; view is clean again. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/b",
			   0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/b",
			   &st, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

test(hosted_unlinkat_semantics)
{
	th_view v;
	th_setup(&v, "fs-unlink");

	/* unlinkat on a dir without AT_REMOVEDIR: EISDIR. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/etc/sub",
			   0, 0, 0, 0), TAWC_EISDIR);
	/* With AT_REMOVEDIR on a non-empty dir's parent content: works on
	 * the empty /etc/sub. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/etc/sub",
			   AT_REMOVEDIR, 0, 0, 0), 0);
	/* unlink on a symlink removes the link, not the target. */
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/lib",
			   0, 0, 0, 0), 0);
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/usr/lib/probe.so",
			   &st, 0, 0, 0), 0);

	th_teardown(&v);
}

/* truncate never opens the target: a reader-less FIFO would block
 * forever in the masked handler. */
test(hosted_truncate_kernel_shapes)
{
	th_view v;
	th_setup(&v, "fs-trunc");

	test_int_eq(th_sys(TAWC_SYS_truncate, "/etc/probe", 4, 0, 0, 0, 0), 0);
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe",
			   &st, 0, 0, 0), 0);
	test_int_eq((long)st.st_size, 4);
	/* Leaf symlinks are followed. */
	test_int_eq(th_sys(TAWC_SYS_truncate, "/lib/probe.so", 1,
			   0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/usr/lib/probe.so",
			   &st, 0, 0, 0), 0);
	test_int_eq((long)st.st_size, 1);

	/* Android's shell domain may not create FIFOs. */
	if (th_sys(TAWC_SYS_mknodat, AT_FDCWD, "/run/fifo",
		   S_IFIFO | 0600, 0, 0, 0) == 0)
		test_int_eq(th_sys(TAWC_SYS_truncate, "/run/fifo",
				   0, 0, 0, 0, 0), TAWC_EINVAL);
	else
		printf("    skipping FIFO truncate (mknod denied)\n");
	test_int_eq(th_sys(TAWC_SYS_truncate, "/etc/sub", 0, 0, 0, 0, 0),
		    TAWC_EISDIR);
	test_int_eq(th_sys(TAWC_SYS_truncate, "/", 0, 0, 0, 0, 0),
		    TAWC_EISDIR);
	test_int_eq(th_sys(TAWC_SYS_truncate, "/etc/probe", -1, 0, 0, 0, 0),
		    TAWC_EINVAL);
	test_int_eq(th_sys(TAWC_SYS_truncate, "/etc/nope", 0, 0, 0, 0, 0),
		    TAWC_ENOENT);

	th_teardown(&v);
}

/* Operands naming "/" or a bind root get the kernel's own errnos. */
test(hosted_root_operand_errnos)
{
	th_view v;
	th_setup(&v, "fs-rootop");
	th_add_bind(&v, "/usr/share/tawc");

	test_int_eq(th_sys(TAWC_SYS_symlinkat, "x", AT_FDCWD, "/", 0, 0, 0),
		    TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/", AT_FDCWD,
			   "/run/x", 0, 0), TAWC_EBUSY);
	test_int_eq(th_sys(TAWC_SYS_renameat, AT_FDCWD, "/", AT_FDCWD,
			   "/run/x", 0, 0), TAWC_EBUSY);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/", 0, 0), TAWC_EBUSY);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/", RENAME_NOREPLACE, 0), TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/usr/share/tawc",
			   AT_FDCWD, "/run/x", 0, 0), TAWC_EBUSY);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/", AT_FDCWD,
			   "/run/x", 0, 0), TAWC_EPERM);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/", 0, 0), TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, "/usr/share/tawc", 0, 0), TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/", 0755, 0, 0, 0),
		    TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/", 0, 0, 0, 0),
		    TAWC_EISDIR);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/", AT_REMOVEDIR,
			   0, 0, 0), TAWC_EBUSY);
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/x", &st,
			   AT_SYMLINK_NOFOLLOW, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

test(hosted_symlinkat_and_readlinkat)
{
	th_view v;
	th_setup(&v, "fs-symlink");

	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/etc/probe", AT_FDCWD,
			   "/run/link", 0, 0, 0), 0);

	char buf[64] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/run/link",
			buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/etc/probe"));
	test_str_eq(buf, "/etc/probe");

	/* NOFOLLOW leaf semantics: lstat sees the link, stat follows. */
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/link",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_true(S_ISLNK(st.st_mode));
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/link",
			   &st, 0, 0, 0), 0);
	test_true(S_ISREG(st.st_mode));

	/* readlinkat on a directory: EINVAL (not a symlink). */
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/etc",
			   buf, sizeof buf - 1, 0, 0), TAWC_EINVAL);
	/* readlinkat on the rootfs root: EINVAL. */
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/",
			   buf, sizeof buf - 1, 0, 0), TAWC_EINVAL);

	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/link",
			   0, 0, 0, 0), 0);
	th_teardown(&v);
}

test(hosted_symlink_absolute_target_clamped_to_view)
{
	th_view v;
	th_setup(&v, "fs-symclamp");

	/* A symlink whose absolute target names a host-existing path must
	 * resolve inside the view (ENOENT), never against the host root. */
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/etc/passwd", AT_FDCWD,
			   "/run/evil", 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/evil",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);

	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/evil",
			   0, 0, 0, 0), 0);
	th_teardown(&v);
}

/* --- dirfd-anchored resolution ---------------------------------------- */

test(hosted_dirfd_relative_resolution_and_dotdot_clamp)
{
	th_view v;
	th_setup(&v, "fs-dirfd");

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc",
			  O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(dfd >= 0);

	/* Plain relative leaf through a guest dirfd. */
	long fd = th_sys(TAWC_SYS_openat, dfd, "probe", O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	/* `..` through the dirfd must clamp at the rootfs root, not walk
	 * into the host parent of the tmpdir. */
	long up = th_sys(TAWC_SYS_openat, dfd, "..",
			 O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(up >= 0);
	struct stat st_up, st_root;
	test_int_eq(fstat((int)up, &st_up), 0);
	test_int_eq(stat(v.root, &st_root), 0);
	test_true(st_up.st_ino == st_root.st_ino &&
		  st_up.st_dev == st_root.st_dev);
	test_int_eq(close((int)up), 0);

	test_int_eq(close((int)dfd), 0);
	th_teardown(&v);
}

/* A failed dirfd lift must not fall back to kernel resolution, which
 * would walk `..` past the rootfs. */
static char lift_fail_link[64];
static bool lift_fail_hook(long nr, const long args[6], long *ret)
{
	if (nr != TAWC_SYS_readlinkat || !args[1] ||
	    strcmp((const char *)args[1], lift_fail_link) != 0)
		return false;
	*ret = TAWC_ENAMETOOLONG;
	return true;
}

test(hosted_dirfd_lift_failure_fails_closed)
{
	th_view v;
	th_setup(&v, "fs-liftfail");

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(dfd >= 0);
	snprintf(lift_fail_link, sizeof lift_fail_link, "/proc/self/fd/%ld",
		 dfd);
	tawcroot_test_raw_hook = lift_fail_hook;
	test_int_eq(th_sys(TAWC_SYS_openat, dfd, "../..",
			   O_RDONLY | O_DIRECTORY, 0, 0, 0),
		    TAWC_ENAMETOOLONG);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(close((int)dfd), 0);

	th_teardown(&v);
}

/* An fd chain under `base` (host) whose host path outgrows /proc's
 * readlink: what fts holds deep in a tree. */
static int deep_dirfd(TestCtx *test_ctx, const char *base)
{
	char name[64];
	memset(name, 'd', sizeof name - 1);
	name[sizeof name - 1] = 0;
	int fd = open(base, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	test_true(fd >= 0);
	for (int i = 0; i < 80; i++) {
		test_int_eq(mkdirat(fd, name, 0755), 0);
		int nfd = openat(fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		test_true(nfd >= 0);
		close(fd);
		fd = nfd;
	}
	char lnk[64], buf[16];
	snprintf(lnk, sizeof lnk, "/proc/self/fd/%d", fd);
	test_int_eq(readlink(lnk, buf, sizeof buf), -1);
	test_int_eq(errno, ENAMETOOLONG);
	return fd;
}

/* Undo deep_dirfd: nftw can't reach that deep. */
static void deep_rmchain(const char *base)
{
	char name[64];
	memset(name, 'd', sizeof name - 1);
	name[sizeof name - 1] = 0;
	int fds[81];
	fds[0] = open(base, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	int n = 0;
	while (n < 80 && fds[n] >= 0) {
		fds[n + 1] = openat(fds[n], name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fds[n + 1] < 0) break;
		n++;
	}
	for (int i = n; i > 0; i--) {
		close(fds[i]);
		(void)unlinkat(fds[i - 1], name, AT_REMOVEDIR);
	}
	if (fds[0] >= 0) close(fds[0]);
}

/* Deep dirfds keep working for what fts does (single names, `..`),
 * without letting `..` or a symlink walk out, and RO binds hold. */
test(hosted_deep_dirfd_relative_ops)
{
	th_view v;
	th_setup(&v, "fs-deep");
	int dfd = deep_dirfd(test_ctx, v.root);
	struct stat st;

	long fd = th_sys(TAWC_SYS_openat, dfd, "f", O_CREAT | O_WRONLY, 0644,
			 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, dfd, "f", &st, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, dfd, "sub", 0755, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, dfd, "sub/../f", &st, 0, 0, 0), 0);
	fd = th_sys(TAWC_SYS_openat, dfd, "..", O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, dfd, "sub", AT_REMOVEDIR, 0, 0, 0),
		    0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, dfd, "f", 0, 0, 0, 0), 0);

	/* A symlink is fine as the untouched leaf, never followed. */
	test_int_eq(symlinkat("/", dfd, "esc"), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, dfd, "esc", &st,
			   AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, dfd, "esc", &st, 0, 0, 0),
		    TAWC_ENAMETOOLONG);
	test_int_eq(th_sys(TAWC_SYS_openat, dfd, "esc/tmp", O_RDONLY, 0, 0, 0),
		    TAWC_ENAMETOOLONG);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, dfd, "esc", 0, 0, 0, 0), 0);

	/* `..` past the vouched-for ancestor: refused. */
	char ups[600] = {0};
	for (int i = 0; i < 150; i++) strcat(ups, "../");
	test_int_eq(th_sys(TAWC_SYS_openat, dfd, ups, O_RDONLY | O_DIRECTORY,
			   0, 0, 0), TAWC_ENAMETOOLONG);
	close(dfd);
	deep_rmchain(v.root);

	/* Under an RO bind: reads pass, writes are EROFS. */
	const char *ro = th_add_bind_ro(&v, "/ro");
	dfd = deep_dirfd(test_ctx, ro);
	test_int_eq(th_sys(TAWC_SYS_fstatat, dfd, ".", &st, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, dfd, "sub", 0755, 0, 0, 0),
		    TAWC_EROFS);
	test_int_eq(th_sys(TAWC_SYS_openat, dfd, "f", O_CREAT | O_WRONLY,
			   0644, 0, 0), TAWC_EROFS);
	close(dfd);
	deep_rmchain(ro);
	th_teardown(&v);
}

test(hosted_relative_path_resolves_through_cwd)
{
	th_view v;
	th_setup(&v, "fs-cwd");

	/* Guest chdir("/etc") → kernel cwd lands inside the rootfs; a
	 * relative open then reverse-translates through the cwd. */
	test_int_eq(th_sys(TAWC_SYS_chdir, "/etc", 0, 0, 0, 0, 0), 0);

	char cwd[256] = {0};
	long n = th_sys(TAWC_SYS_getcwd, cwd, sizeof cwd, 0, 0, 0, 0);
	test_int_eq(n, 5);  /* "/etc" + NUL, getcwd counts the NUL */
	test_str_eq(cwd, "/etc");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

/* --- two-path handlers: EFAULT on either side -------------------------- */

test(hosted_two_path_handlers_efault_either_side)
{
	th_view v;
	th_setup(&v, "fs-efault2");

	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, WILD_PTR,
			   AT_FDCWD, "/run/x", 0, 0), TAWC_EFAULT);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/etc/probe",
			   AT_FDCWD, WILD_PTR, 0, 0), TAWC_EFAULT);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, WILD_PTR,
			   AT_FDCWD, "/run/x", 0, 0), TAWC_EFAULT);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, WILD_PTR, AT_FDCWD,
			   "/run/x", 0, 0, 0), TAWC_EFAULT);

	/* And no side effects from the half-good args. */
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/x",
			   &st, AT_SYMLINK_NOFOLLOW, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

/* --- bind routing ------------------------------------------------------ */

test(hosted_bind_dst_routes_to_bind_src)
{
	th_view v;
	th_setup(&v, "fs-bind");
	th_add_bind(&v, "/mnt/host");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/mnt/host/probe.txt",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[32] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-bind\n");
	test_int_eq(close((int)fd), 0);

	/* Longest-prefix match: /mnt alone still resolves in the rootfs
	 * (which has no /mnt) → ENOENT, not the bind. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/mnt",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

test(hosted_bind_dirfd_dotdot_clamps_at_bind_boundary)
{
	th_view v;
	th_setup(&v, "fs-bindup");
	th_add_bind(&v, "/mnt/host");

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/mnt/host",
			  O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(dfd >= 0);

	/* `..` from the bind dst goes to guest /mnt → rootfs (no such
	 * dir) — definitely NOT the host tmpdir parent, where the rootfs
	 * tree itself ("tawcroot-hosted-fs-bindup-<pid>") is visible. */
	long rv = th_sys(TAWC_SYS_faccessat, dfd, "../../etc/probe",
			 0 /*F_OK*/, 0, 0, 0);
	test_int_eq(rv, 0);  /* clamps to rootfs /etc/probe */

	char evil[4200];
	snprintf(evil, sizeof evil, "../%s", "..");
	long esc = th_sys(TAWC_SYS_openat, dfd, evil,
			  O_PATH | O_DIRECTORY, 0, 0, 0);
	if (esc >= 0) {
		/* If it opened, it must be the rootfs root, not the host
		 * parent of the bind src. */
		struct stat st_got, st_root;
		test_int_eq(fstat((int)esc, &st_got), 0);
		test_int_eq(stat(v.root, &st_root), 0);
		test_true(st_got.st_ino == st_root.st_ino &&
			  st_got.st_dev == st_root.st_dev);
		test_int_eq(close((int)esc), 0);
	}

	test_int_eq(close((int)dfd), 0);
	th_teardown(&v);
}

test(hosted_utimensat_null_path_reserved_dirfd_ebadf)
{
	th_view v;
	th_setup(&v, "fs-utimefd");

	/* NULL pathname (glibc futimens shape) operates on dirfd directly;
	 * a reserved dirfd must answer EBADF (fdtab.h contract), not touch
	 * the rootfs dir's timestamps. */
	test_int_eq(th_sys(TAWC_SYS_utimensat, tawcroot_rootfs_fd,
			   0 /*NULL path*/, 0 /*times=now*/, 0, 0, 0),
		    TAWC_EBADF);

	/* The same shape on an ordinary guest fd passes through. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(th_sys(TAWC_SYS_utimensat, fd, 0, 0, 0, 0, 0), 0);
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

/* Kernel buffer contracts: getcwd's length includes the NUL and a
 * short buffer is ERANGE; readlink truncates silently, bufsiz <= 0 is
 * EINVAL before anything else. */
test(hosted_getcwd_readlink_buffer_shapes)
{
	th_view v;
	th_setup(&v, "fs-bufs");
	test_int_eq(th_sys(TAWC_SYS_chdir, "/etc", 0, 0, 0, 0, 0), 0);
	char buf[16];
	test_int_eq(th_sys(TAWC_SYS_getcwd, buf, sizeof buf, 0, 0, 0, 0), 5);
	test_str_eq(buf, "/etc");
	test_int_eq(th_sys(TAWC_SYS_getcwd, buf, 4, 0, 0, 0, 0), TAWC_ERANGE);
	test_int_eq(th_sys(TAWC_SYS_getcwd, buf, 0, 0, 0, 0, 0), TAWC_ERANGE);
	memset(buf, 'x', sizeof buf);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/lib", buf, 3,
			   0, 0), 3);
	test_true(memcmp(buf, "usrx", 4) == 0);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/lib", buf, 0,
			   0, 0), TAWC_EINVAL);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, WILD_PTR, buf, 0,
			   0, 0), TAWC_EINVAL);
	th_teardown(&v);
}

/* faccessat2 flags can't be honoured (Android traps NR 439): ENOSYS
 * sends libc to its own emulation; flags 0 behaves as faccessat. */
test(hosted_faccessat2_flags)
{
	th_view v;
	th_setup(&v, "fs-access2");
	test_int_eq(th_sys(TAWC_SYS_faccessat2, AT_FDCWD, "/etc/probe",
			   R_OK, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_faccessat2, AT_FDCWD, "/etc/nope",
			   F_OK, 0, 0, 0), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_faccessat2, AT_FDCWD, "/etc/probe",
			   R_OK, AT_EACCESS, 0, 0), TAWC_ENOSYS);
	/* Plain faccessat ignores the junk 4th register. */
	test_int_eq(th_sys(TAWC_SYS_faccessat, AT_FDCWD, "/etc/probe",
			   R_OK, AT_EACCESS, 0, 0), 0);
	th_teardown(&v);
}

test(hosted_inotify_add_watch_translates)
{
	th_view v;
	th_setup(&v, "fs-inotify");
	int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	test_true(in >= 0);
	test_true(th_sys(TAWC_SYS_inotify_add_watch, in, "/run", IN_CREATE,
			 0, 0, 0) >= 0);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/new",
			 O_WRONLY | O_CREAT, 0600, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	union { struct inotify_event ev; char b[256]; } u;
	test_true(read(in, &u, sizeof u) > (ssize_t)sizeof u.ev);
	test_true(u.ev.mask & IN_CREATE);
	test_str_eq(u.ev.name, "new");
	/* The root itself, and a missing path. */
	test_true(th_sys(TAWC_SYS_inotify_add_watch, in, "/",
			 IN_DONT_FOLLOW | IN_ATTRIB, 0, 0, 0) >= 0);
	test_int_eq(th_sys(TAWC_SYS_inotify_add_watch, in, "/nope",
			   IN_CREATE, 0, 0, 0), TAWC_ENOENT);
	test_int_eq(close(in), 0);
	th_teardown(&v);
}

#if defined(__x86_64__)
/* The 19 x86_64 non-*at aliases, each against the effect its *at
 * handler gives. */
test(hosted_legacy_fs_aliases)
{
	th_view v;
	th_setup(&v, "fs-legacy");
	struct stat st;
	char buf[64] = {0};
	struct utimbuf ut = { 3000, 4000 };
	struct timeval tv[2] = { { 1000, 5 }, { 2000, 7 } };
	struct timeval bad[2] = { { 0, 1000000 }, { 0, 0 } };
	long etc = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(etc >= 0);
	enum { FD = 1000000 };  /* want: an fd, closed after */
	const struct { long nr, a, b, c, want; } steps[] = {
		{ TAWC_SYS_open,   (long)"/etc/probe", O_RDONLY, 0, FD },
		{ TAWC_SYS_open,   (long)"/etc/nope", O_RDONLY, 0, TAWC_ENOENT },
		{ TAWC_SYS_creat,  (long)"/run/c", 0600, 0, FD },
		{ TAWC_SYS_stat,   (long)"/lib/probe.so", (long)&st, 0, 0 },
		{ TAWC_SYS_lstat,  (long)"/lib", (long)&st, 0, 0 },
		{ TAWC_SYS_access, (long)"/etc/probe", R_OK, 0, 0 },
		{ TAWC_SYS_access, (long)"/etc/nope", F_OK, 0, TAWC_ENOENT },
		{ TAWC_SYS_readlink, (long)"/lib", (long)buf, sizeof buf - 1, 7 },
		{ TAWC_SYS_chmod,  (long)"/run/c", 0640, 0, 0 },
		{ TAWC_SYS_symlink, (long)"/nope", (long)"/run/dangle", 0, 0 },
		{ TAWC_SYS_chown,  (long)"/run/dangle", 0, 0, TAWC_ENOENT },
		{ TAWC_SYS_lchown, (long)"/run/dangle", 0, 0, 0 },
		{ TAWC_SYS_mkdir,  (long)"/run/d", 0755, 0, 0 },
		{ TAWC_SYS_rmdir,  (long)"/run/c", 0, 0, TAWC_ENOTDIR },
		{ TAWC_SYS_rmdir,  (long)"/run/d", 0, 0, 0 },
		{ TAWC_SYS_unlink, (long)"/etc/sub", 0, 0, TAWC_EISDIR },
		{ TAWC_SYS_link,   (long)"/run/c", (long)"/run/c2", 0, 0 },
		{ TAWC_SYS_rename, (long)"/run/c2", (long)"/run/c3", 0, 0 },
		{ TAWC_SYS_unlink, (long)"/run/c3", 0, 0, 0 },
		{ TAWC_SYS_mknod,  (long)"/run/fifo", S_IFIFO | 0600, 0, 0 },
		{ TAWC_SYS_utime,  (long)"/run/c", 0, 0, 0 },
		{ TAWC_SYS_utimes, (long)"/run/c", (long)bad, 0, TAWC_EINVAL },
		{ TAWC_SYS_futimesat, etc, (long)"probe", (long)bad,
		  TAWC_EINVAL },
		{ TAWC_SYS_futimesat, etc, (long)"probe", (long)tv, 0 },
		{ TAWC_SYS_utimes, (long)"/run/c", (long)tv, 0, 0 },
		{ TAWC_SYS_utime,  (long)"/run/c", (long)&ut, 0, 0 },
	};
	for (size_t i = 0; i < sizeof steps / sizeof *steps; i++) {
		long rv = th_sys(steps[i].nr, steps[i].a, steps[i].b,
				 steps[i].c, 0, 0, 0);
		if (steps[i].want == FD) {
			test_true(rv >= 0);
			if (rv >= 0) close((int)rv);
		} else {
			test_int_eq(rv, steps[i].want);
		}
	}
	test_true(memcmp(buf, "usr/lib", 7) == 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/c", &st, 0, 0, 0),
		    0);
	test_int_eq((int)(st.st_mode & 07777), 0640);
	test_int_eq((long)st.st_mtime, 4000);
	test_int_eq((long)st.st_atime, 3000);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe", &st, 0,
			   0, 0), 0);
	test_int_eq((long)st.st_mtime, 2000);
	test_int_eq((long)st.st_mtim.tv_nsec, 7000);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/fifo", &st, 0,
			   0, 0), 0);
	test_true(S_ISFIFO(st.st_mode));
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/d", &st, 0,
			   0, 0), TAWC_ENOENT);
	test_int_eq(close((int)etc), 0);
	th_teardown(&v);
}
#endif

/* AT_EMPTY_PATH utimensat must hand the kernel our own "", never the
 * guest pointer a sibling thread could rewrite after the check. */
static long seen_utimens_path;
static bool utimens_path_hook(long nr, const long args[6], long *ret)
{
	(void)ret;
	if (nr == TAWC_SYS_utimensat) seen_utimens_path = args[1];
	return false;
}

test(hosted_utimensat_empty_path_uses_own_copy)
{
	th_view v;
	th_setup(&v, "fs-utimeep");
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	static char guest_empty[1];
	tawcroot_test_raw_hook = utimens_path_hook;
	test_int_eq(th_sys(TAWC_SYS_utimensat, fd, guest_empty, 0,
			   AT_EMPTY_PATH, 0, 0), 0);
	tawcroot_test_raw_hook = NULL;
	test_true(seen_utimens_path != (long)guest_empty);
	test_int_eq(close((int)fd), 0);
	th_teardown(&v);
}

/* Nothing is created, moved or removed at `.` or `..`, by any spelling:
 * dropping the dots would act on the directory itself. */
test(hosted_dot_leaf_is_refused)
{
	th_view v;
	th_setup(&v, "dotleaf");
	char p[4300];
	snprintf(p, sizeof p, "%s/run/d/s", v.root);
	test_true(rh_mkdir_p(p, 0755));
	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/d/s",
			  O_PATH | O_DIRECTORY, 0, 0, 0);
	test_true(dfd >= 0);

	const struct { int dirfd; const char *path; } there[] = {
		{ AT_FDCWD, "/run/d/." }, { AT_FDCWD, "/run/d/s/.." },
		{ AT_FDCWD, "/run/d/s/../" }, { (int)dfd, ".." },
		{ (int)dfd, "../" }, { (int)dfd, "../../d/." },
	};
	for (size_t i = 0; i < sizeof there / sizeof there[0]; i++) {
		int at = there[i].dirfd;
		const char *d = there[i].path;
		size_t n = strlen(d);
		while (d[n - 1] == '/') n--;
		int up = n >= 2 && d[n - 2] == '.';
		test_int_eq(th_sys(TAWC_SYS_mkdirat, at, d, 0755, 0, 0, 0),
			    TAWC_EEXIST);
		test_int_eq(th_sys(TAWC_SYS_symlinkat, "x", at, d, 0, 0, 0),
			    TAWC_EEXIST);
		test_int_eq(th_sys(TAWC_SYS_unlinkat, at, d, AT_REMOVEDIR,
				   0, 0, 0), (up ? TAWC_ENOTEMPTY : TAWC_EINVAL));
		test_int_eq(th_sys(TAWC_SYS_unlinkat, at, d, 0, 0, 0, 0),
			    -EISDIR);
		test_int_eq(th_sys(TAWC_SYS_renameat2, at, d, AT_FDCWD,
				   "/run/moved", 0, 0), -EBUSY);
		test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/etc/sub",
				   at, d, 0, 0), -EBUSY);
	}
	test_int_eq(access(p, F_OK), 0);
	/* A link before the dots resolves in the view, never on the host
	 * (which has /proc but no /run/d; the rootfs the reverse). */
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/run/d", AT_FDCWD, "/run/in",
			   0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/in/.", 0755,
			   0, 0, 0), TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/proc", AT_FDCWD, "/run/out",
			   0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/out/.", 0755,
			   0, 0, 0), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/new/.", 0755,
			   0, 0, 0), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/new/", 0755,
			   0, 0, 0), 0);
	test_int_eq(close((int)dfd), 0);
	th_teardown(&v);
}
