/* Hosted fs-handler scenarios that used to live only in the testhost
 * rootfs smoke: dirfd/cwd spellings, bind boundaries, readlink on
 * directories, O_CREAT through a dangling symlink, utimensat NOFOLLOW,
 * mknod and the identity-gated permission fakes. See hosted.h. */

#include <cleat/test.h>

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hosted.h"
#include "../integration/rootfs_helpers.h"

#include "errno_neg.h"
#include "identity.h"
#include "path.h"
#include "sysnr.h"

static const char *hp(th_view *v, const char *guest)
{
	static char buf[4400];
	snprintf(buf, sizeof buf, "%s%s", v->root, guest);
	return buf;
}

static bool same_inode(int fd, const char *host)
{
	struct stat a, b;
	return fstat(fd, &a) == 0 && stat(host, &b) == 0 &&
	       a.st_ino == b.st_ino && a.st_dev == b.st_dev;
}

/* Fail every raw `fail_nr` with `fail_err`; everything else passes. */
static long fail_nr, fail_err;
static bool fail_hook(long nr, const long args[6], long *ret)
{
	(void)args;
	if (nr != fail_nr) return false;
	*ret = fail_err;
	return true;
}
static void fail_raw(long nr, long err)
{
	fail_nr = nr;
	fail_err = err;
	tawcroot_test_raw_hook = fail_hook;
}

/* Relative paths off a guest dirfd go through the translator too: an
 * absolute-target symlink stays clamped and `..` spellings fold at the
 * rootfs root. */
test(fsx_dirfd_relative_spellings)
{
	th_view v;
	th_setup(&v, "fsx-dirfd");
	test_int_eq(symlink("/etc/passwd", hp(&v, "/etc/host-secret")), 0);

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc",
			  O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(dfd >= 0);
	test_int_eq(th_sys(TAWC_SYS_openat, dfd, "host-secret", O_RDONLY,
			   0, 0, 0), TAWC_ENOENT);
	long up = th_sys(TAWC_SYS_openat, dfd, "./..",
			 O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(up >= 0);
	test_true(same_inode((int)up, v.root));
	test_int_eq(close((int)up), 0);
	long fd = th_sys(TAWC_SYS_openat, dfd, "..//../etc/probe", O_RDONLY,
			 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	test_int_eq(close((int)dfd), 0);
	th_teardown(&v);
}

/* `..` from a bind dst dirfd must not walk the host tree beside the
 * bind src: a sibling of the src that shares its name prefix is
 * unreachable. */
test(fsx_bind_dirfd_cannot_reach_host_sibling)
{
	th_view v;
	th_setup(&v, "fsx-bindsib");
	const char *src = th_add_bind(&v, "/mnt/host");
	char sib[4300], p[4400], rel[4400];
	snprintf(sib, sizeof sib, "%s-evil", src);
	test_true(rh_mkdir_p(sib, 0755));
	snprintf(p, sizeof p, "%s/secret", sib);
	test_true(rh_write_text(p, "x\n"));
	snprintf(rel, sizeof rel, "../%s-evil/secret", strrchr(src, '/') + 1);

	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/mnt/host",
			  O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(dfd >= 0);
	test_true(th_sys(TAWC_SYS_faccessat, dfd, rel, F_OK, 0, 0, 0) != 0);
	test_int_eq(close((int)dfd), 0);

	rh_rmrf(sib);
	th_teardown(&v);
}

/* `cd` into a bind dst leaves the kernel cwd at the bind src: getcwd
 * and relative paths must map back through the bind table. */
test(fsx_cwd_inside_bind)
{
	th_view v;
	th_setup(&v, "fsx-cwdbind");
	th_add_bind(&v, "/mnt/host");

	test_int_eq(th_sys(TAWC_SYS_chdir, "/mnt/host", 0, 0, 0, 0, 0), 0);
	char cwd[256] = {0};
	test_int_eq(th_sys(TAWC_SYS_getcwd, cwd, sizeof cwd, 0, 0, 0, 0), 10);
	test_str_eq(cwd, "/mnt/host");
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "probe.txt", O_RDONLY,
			 0, 0, 0);
	test_true(fd >= 0);
	char buf[16] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-bind\n");
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

/* A kernel cwd in "<rootfs>-evil/foo" shares the rootfs path as a byte
 * prefix but is outside the view. */
test(fsx_cwd_in_prefix_sibling_is_outside_view)
{
	th_view v;
	th_setup(&v, "fsx-prefix");
	char sib[4300], p[4400];
	snprintf(sib, sizeof sib, "%s-evil/foo", v.root);
	test_true(rh_mkdir_p(sib, 0755));
	snprintf(p, sizeof p, "%s/host-secret", sib);
	test_true(rh_write_text(p, "x\n"));

	test_int_eq(chdir(sib), 0);
	char cwd[256];
	test_int_eq(th_sys(TAWC_SYS_getcwd, cwd, sizeof cwd, 0, 0, 0, 0),
		    TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "host-secret",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);

	snprintf(sib, sizeof sib, "%s-evil", v.root);
	th_teardown(&v);
	rh_rmrf(sib);
}

/* The rootfs root and a bind dst are directories, not links: EINVAL
 * (glibc realpath("/proc/self/exe") aborts on anything else). */
test(fsx_readlink_on_view_roots_is_einval)
{
	th_view v;
	th_setup(&v, "fsx-rlroot");
	th_add_bind(&v, "/mnt/host");
	char buf[64];
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/", buf,
			   sizeof buf, 0, 0), TAWC_EINVAL);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/mnt/host", buf,
			   sizeof buf, 0, 0), TAWC_EINVAL);
	th_teardown(&v);
}

/* O_CREAT without O_EXCL follows a dangling symlink leaf and creates
 * the target inside the view; O_EXCL never follows. */
test(fsx_creat_through_dangling_symlink)
{
	th_view v;
	th_setup(&v, "fsx-creat");
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/run/created", AT_FDCWD,
			   "/run/dangling", 0, 0, 0), 0);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/dangling",
			 O_WRONLY | O_CREAT, 0644, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	struct stat st;
	test_int_eq(lstat(hp(&v, "/run/created"), &st), 0);
	test_true(S_ISREG(st.st_mode));

	test_int_eq(unlink(hp(&v, "/run/created")), 0);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/dangling",
			   O_WRONLY | O_CREAT | O_EXCL, 0644, 0, 0),
		    TAWC_EEXIST);
	th_teardown(&v);
}

/* utimensat AT_SYMLINK_NOFOLLOW stamps the link, not its target
 * (libarchive restoring symlink times); without the flag it follows. */
test(fsx_utimensat_nofollow_targets_link)
{
	th_view v;
	th_setup(&v, "fsx-utime");
	test_true(rh_write_text(hp(&v, "/run/target"), "t\n"));
	test_int_eq(symlink("target", hp(&v, "/run/link")), 0);
	struct stat before;
	test_int_eq(stat(hp(&v, "/run/target"), &before), 0);

	struct timespec ts[2] = { { 1234567890, 0 }, { 1234567890, 0 } };
	test_int_eq(th_sys(TAWC_SYS_utimensat, AT_FDCWD, "/run/link", ts,
			   AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	struct stat st;
	test_int_eq(lstat(hp(&v, "/run/link"), &st), 0);
	test_int_eq((long)st.st_mtime, 1234567890L);
	test_int_eq(stat(hp(&v, "/run/target"), &st), 0);
	test_int_eq((long)st.st_mtime, (long)before.st_mtime);

	ts[1].tv_sec = 1234567891;
	test_int_eq(th_sys(TAWC_SYS_utimensat, AT_FDCWD, "/run/link", ts,
			   0, 0, 0), 0);
	test_int_eq(stat(hp(&v, "/run/target"), &st), 0);
	test_int_eq((long)st.st_mtime, 1234567891L);
	th_teardown(&v);
}

/* Device mknod needs CAP_MKNOD: under virtual root a refused one
 * degrades to an empty regular file; EEXIST and a genuine identity
 * drop stay honest. FIFOs are real (host-only: shell SELinux denies
 * mknod on device scratch). */
test(fsx_mknodat_shapes)
{
	th_view v;
	th_setup(&v, "fsx-mknod");
	struct stat st;
#if !defined(__ANDROID__)
	test_int_eq(th_sys(TAWC_SYS_mknodat, AT_FDCWD, "/run/fifo",
			   S_IFIFO | 0644, 0, 0, 0), 0);
	test_int_eq(lstat(hp(&v, "/run/fifo"), &st), 0);
	test_true(S_ISFIFO(st.st_mode));
# if defined(__x86_64__)
	test_int_eq(th_sys(TAWC_SYS_mknod, "/run/fifo2", S_IFIFO | 0644,
			   0, 0, 0, 0), 0);
	test_int_eq(lstat(hp(&v, "/run/fifo2"), &st), 0);
	test_true(S_ISFIFO(st.st_mode));
# endif
#endif
	const long chr = S_IFCHR | 0644, dev = (1 << 8) | 3;
	fail_raw(TAWC_SYS_mknodat, TAWC_EPERM);
	test_int_eq(th_sys(TAWC_SYS_mknodat, AT_FDCWD, "/run/null", chr, dev,
			   0, 0), 0);
	test_int_eq(lstat(hp(&v, "/run/null"), &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq(th_sys(TAWC_SYS_mknodat, AT_FDCWD, "/run/null", chr, dev,
			   0, 0), TAWC_EEXIST);

	test_int_eq(th_sys(TAWC_SYS_setresuid, 994, 994, 994, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mknodat, AT_FDCWD, "/run/null2", chr, dev,
			   0, 0), TAWC_EPERM);
	test_int_eq(lstat(hp(&v, "/run/null2"), &st), -1);
	tawcroot_test_raw_hook = NULL;
	tawcroot_identity_reset();
	th_teardown(&v);
}

/* chmod/chown permission errors read as success for virtual root only;
 * missing paths and bad fds stay honest, and a permitted chmod really
 * applies. */
test(fsx_perm_fakes_gate_on_identity)
{
	th_view v;
	th_setup(&v, "fsx-perm");

	test_int_eq(th_sys(TAWC_SYS_fchmodat, AT_FDCWD, "/etc/probe", 0604,
			   0, 0, 0), 0);
	struct stat st;
	test_int_eq(stat(hp(&v, "/etc/probe"), &st), 0);
	test_int_eq((long)(st.st_mode & 07777), 0604L);
	test_int_eq(th_sys(TAWC_SYS_fchmodat, AT_FDCWD, "/nope", 0644,
			   0, 0, 0), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_fchownat, AT_FDCWD, "/nope", 0, 0,
			   0, 0), TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_fchown, -1, 0, 0, 0, 0, 0), TAWC_EBADF);

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe", O_RDONLY,
			 0, 0, 0);
	test_true(fd >= 0);
	static const long nrs[] = { TAWC_SYS_fchmodat, TAWC_SYS_fchownat,
				    TAWC_SYS_fchown };
	for (int dropped = 0; dropped < 2; dropped++) {
		if (dropped)
			test_int_eq(th_sys(TAWC_SYS_setresuid, 994, 994, 994,
					   0, 0, 0), 0);
		long want = dropped ? TAWC_EPERM : 0;
		for (size_t i = 0; i < sizeof nrs / sizeof nrs[0]; i++) {
			fail_raw(nrs[i], TAWC_EPERM);
			long rv = nrs[i] == TAWC_SYS_fchown
				? th_sys(nrs[i], fd, 0, 0, 0, 0, 0)
				: th_sys(nrs[i], AT_FDCWD, "/etc/probe",
					 nrs[i] == TAWC_SYS_fchmodat ? 0644 : 0,
					 0, 0, 0);
			if (rv != want)
				printf("    nr %ld dropped=%d\n", nrs[i], dropped);
			test_int_eq(rv, want);
		}
	}
	tawcroot_test_raw_hook = NULL;
	tawcroot_identity_reset();
	test_int_eq(close((int)fd), 0);
	th_teardown(&v);
}
