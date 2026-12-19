/* Hosted tests for /dev/shm migrate-on-narrower-reopen (shm.h).
 *
 * The host allows open() of /proc/self/fd/<memfd>; Android SELinux
 * doesn't. deny_memfd_reopen reproduces the device: any openat whose
 * target reads back as a /memfd: magic link fails EACCES, so the
 * handler takes the migration path it takes on the phone. */

#include <cleat/test.h>

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hosted.h"
#include "linkstore_fixture.h"

#include "errno_neg.h"
#include "fdtab.h"
#include "path.h"
#include "shm.h"
#include "sysnr.h"

static int denied;
static bool deny_memfd_reopen(long nr, const long args[6], long *ret)
{
	if (nr != TAWC_SYS_openat) return false;
	char link[64];
	ssize_t n = readlinkat((int)args[0], (const char *)args[1], link,
			       sizeof link);
	if (n < 7 || memcmp(link, "/memfd:", 7) != 0) return false;
	denied++;
	*ret = TAWC_EACCES;
	return true;
}

static int is_memfd(int fd)
{
	char p[64], link[64];
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	ssize_t n = readlink(p, link, sizeof link);
	return n >= 7 && memcmp(link, "/memfd:", 7) == 0;
}

test(hosted_shm_ro_reopen_migrates_to_file)
{
	th_view v;
	th_setup(&v, "shm-mig");
	tawcroot_test_raw_hook = deny_memfd_reopen;

	long a = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/seg",
			O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600, 0, 0);
	test_true(a >= 0);
	test_true(is_memfd((int)a));
	test_int_eq(write((int)a, "hello", 5), 5);

	long b = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/seg",
			O_RDONLY | O_CLOEXEC, 0, 0, 0);
	test_true(b >= 0);
	test_true(denied > 0);
	test_int_eq(fcntl((int)b, F_GETFL) & O_ACCMODE, O_RDONLY);
	test_int_eq(write((int)b, "x", 1), -1);

	/* Guest fd swapped in place: same number, now the file, contents
	 * + offset + CLOEXEC kept. */
	test_false(is_memfd((int)a));
	test_int_eq(lseek((int)a, 0, SEEK_CUR), 5);
	test_true(fcntl((int)a, F_GETFD) & FD_CLOEXEC);
	char buf[8] = { 0 };
	test_int_eq(pread((int)b, buf, 5, 0), 5);
	test_str_eq(buf, "hello");
	test_int_eq(pwrite((int)a, "HE", 2, 0), 2);
	test_int_eq(pread((int)b, buf, 5, 0), 5);
	test_str_eq(buf, "HEllo");

	/* The broker's segment is the file too: later opens reopen it
	 * directly — own descriptions. */
	denied = 0;
	long c = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/seg",
			O_RDONLY, 0, 0, 0);
	test_true(c >= 0);
	test_int_eq(denied, 0);
	test_int_eq(fcntl((int)c, F_GETFL) & O_ACCMODE, O_RDONLY);
	test_int_eq(lseek((int)c, 0, SEEK_CUR), 0);

	/* Seal emulation on the migrated file. */
	test_int_eq(th_sys(TAWC_SYS_fcntl, b, F_GET_SEALS, 0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fcntl, a, F_ADD_SEALS,
			   F_SEAL_SHRINK | F_SEAL_GROW, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fcntl, b, F_GET_SEALS, 0, 0, 0, 0),
		    (F_SEAL_SHRINK | F_SEAL_GROW));
	test_int_eq(th_sys(TAWC_SYS_fcntl, b, F_ADD_SEALS, F_SEAL_WRITE,
			   0, 0, 0), TAWC_EPERM);
	test_int_eq(th_sys(TAWC_SYS_fcntl, a, F_ADD_SEALS, 0x1000, 0, 0, 0),
		    TAWC_EINVAL);
	test_int_eq(th_sys(TAWC_SYS_fcntl, a, F_ADD_SEALS, F_SEAL_SEAL,
			   0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fcntl, a, F_ADD_SEALS, F_SEAL_WRITE,
			   0, 0, 0), TAWC_EPERM);

	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/seg",
			   0, 0, 0, 0), 0);
	test_int_eq(close((int)a), 0);
	test_int_eq(close((int)b), 0);
	test_int_eq(close((int)c), 0);
	th_teardown(&v);
}

/* Each safety check keeps today's dup fallback (O_RDWR description,
 * segment stays a memfd). */
static void check_fallback(TestCtx *test_ctx, int a)
{
	long b = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/fb",
			O_RDONLY, 0, 0, 0);
	test_true(b >= 0);
	test_int_eq(fcntl((int)b, F_GETFL) & O_ACCMODE, O_RDWR);
	test_true(is_memfd((int)b));
	if (a >= 0) test_true(is_memfd(a));
	test_int_eq(close((int)b), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/fb",
			   0, 0, 0, 0), 0);
}

static long create_fb(TestCtx *test_ctx)
{
	long a = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/fb",
			O_RDWR | O_CREAT | O_EXCL, 0600, 0, 0);
	test_true(a >= 0);
	return a;
}

test(hosted_shm_ro_reopen_fallback_when_mapped)
{
	th_view v;
	th_setup(&v, "shm-fb-map");
	tawcroot_test_raw_hook = deny_memfd_reopen;
	long a = create_fb(test_ctx);
	test_int_eq(ftruncate((int)a, 4096), 0);
	void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, (int)a, 0);
	test_true(m != MAP_FAILED);
	check_fallback(test_ctx, (int)a);
	test_int_eq(munmap(m, 4096), 0);
	test_int_eq(close((int)a), 0);
	th_teardown(&v);
}

/* Every fd of ours naming the segment moves with it. */
test(hosted_shm_ro_reopen_migrates_dups_too)
{
	th_view v;
	th_setup(&v, "shm-dup");
	tawcroot_test_raw_hook = deny_memfd_reopen;
	long a = create_fb(test_ctx);
	int d = dup((int)a);
	test_true(d >= 0);
	long b = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/fb", O_RDONLY,
			0, 0, 0);
	test_true(b >= 0);
	test_int_eq(fcntl((int)b, F_GETFL) & O_ACCMODE, O_RDONLY);
	test_false(is_memfd((int)a));
	test_false(is_memfd(d));
	test_int_eq(write(d, "z", 1), 1);
	char c = 0;
	test_int_eq(pread((int)b, &c, 1, 0), 1);
	test_int_eq(c, 'z');
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/fb",
			   0, 0, 0, 0), 0);
	test_int_eq(close((int)b), 0);
	test_int_eq(close(d), 0);
	test_int_eq(close((int)a), 0);
	th_teardown(&v);
}

/* Nothing else of ours holds it (closed, or its number reused): it
 * is still only ours as far as anyone can see, and migrates. */
static void check_migrates_alone(TestCtx *test_ctx)
{
	long b = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/fb",
			O_RDONLY, 0, 0, 0);
	test_true(b >= 0);
	test_int_eq(fcntl((int)b, F_GETFL) & O_ACCMODE, O_RDONLY);
	test_false(is_memfd((int)b));
	test_int_eq(close((int)b), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/fb",
			   0, 0, 0, 0), 0);
}

test(hosted_shm_ro_reopen_migrates_when_guest_fd_closed)
{
	th_view v;
	th_setup(&v, "shm-fb-close");
	tawcroot_test_raw_hook = deny_memfd_reopen;
	long a = create_fb(test_ctx);
	test_int_eq(close((int)a), 0);
	check_migrates_alone(test_ctx);
	th_teardown(&v);
}

test(hosted_shm_ro_reopen_migrates_when_guest_fd_reused)
{
	th_view v;
	th_setup(&v, "shm-fb-reuse");
	tawcroot_test_raw_hook = deny_memfd_reopen;
	long a = create_fb(test_ctx);
	test_int_eq(close((int)a), 0);
	/* Same number, different object. */
	int o = open("/dev/null", O_RDONLY);
	test_int_eq(o, (int)a);
	check_migrates_alone(test_ctx);
	test_int_eq(close(o), 0);
	th_teardown(&v);
}

/* A /proc/self/fd reopen of a /dev/shm segment's fd is the broker's
 * business: migrating it locally would leave the broker serving the
 * memfd. It gets the kernel's EACCES instead. */
test(hosted_shm_proc_fd_reopen_of_segment_not_migrated)
{
	th_view v;
	th_setup(&v, "shm-procseg");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	tawcroot_test_raw_hook = deny_memfd_reopen;
	long a = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/ps",
			O_RDWR | O_CREAT | O_EXCL, 0600, 0, 0);
	test_true(a >= 0);
	test_true(is_memfd((int)a));
	char p[64];
	snprintf(p, sizeof p, "/proc/self/fd/%ld", a);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, p, O_RDONLY, 0, 0, 0),
		    TAWC_EACCES);
	test_true(is_memfd((int)a));
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/ps",
			   0, 0, 0, 0), 0);
	test_int_eq(close((int)a), 0);
	th_teardown(&v);
}

/* Names are the broker's: link, rename and unlink act on them, and a
 * segment outlives its name while an fd holds it. */
test(hosted_shm_names_link_rename_unlink)
{
	th_view v;
	th_setup(&v, "shm-names");
	long a = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/n1",
			O_RDWR | O_CREAT | O_EXCL, 0640, 0, 0);
	test_true(a >= 0);
	test_int_eq(write((int)a, "abc", 3), 3);
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/dev/shm/n1", &st,
			   0, 0, 0), 0);
	test_int_eq(st.st_size, 3);
	test_int_eq(st.st_mode & 07777, 0640);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/dev/shm/n1",
			   AT_FDCWD, "/dev/shm/n2", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/dev/shm/n1",
			   AT_FDCWD, "/dev/shm/n2", 0, 0), TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/dev/shm/n1",
			   AT_FDCWD, "/tmp/x", 0, 0), TAWC_EXDEV);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/dev/shm/n1",
			   AT_FDCWD, "/dev/shm/n1", 0, 0), TAWC_EEXIST);
	test_int_eq(th_sys(TAWC_SYS_linkat, AT_FDCWD, "/dev/shm/n1",
			   AT_FDCWD, "/dev/shm/n2", 0x8000, 0), TAWC_EINVAL);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/dev/shm/n1", &st,
			   0, 0, 0), 0);
	test_int_eq(st.st_nlink, 2);
	/* Two names of one segment: rename is a no-op, both stay. */
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/dev/shm/n1",
			   AT_FDCWD, "/dev/shm/n2", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_faccessat, AT_FDCWD, "/dev/shm/n1",
			   F_OK, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/dev/shm/n2",
			   AT_FDCWD, "/dev/shm/n3", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/dev/shm/n3",
			   AT_FDCWD, "/dev/shm/n1", RENAME_NOREPLACE, 0),
		    TAWC_EEXIST);
	/* EXCHANGE swaps the names: n4 (empty) and n3 trade places. */
	long x = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/n4",
			O_RDWR | O_CREAT | O_EXCL, 0600, 0, 0);
	test_true(x >= 0);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/dev/shm/n3",
			   AT_FDCWD, "/dev/shm/n4", RENAME_EXCHANGE, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/dev/shm/n4", &st,
			   0, 0, 0), 0);
	test_int_eq(st.st_size, 3);
	test_int_eq(th_sys(TAWC_SYS_renameat2, AT_FDCWD, "/dev/shm/n3",
			   AT_FDCWD, "/dev/shm/n4", RENAME_EXCHANGE, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/n4",
			   0, 0, 0, 0), 0);
	test_int_eq(close((int)x), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/n1",
			   0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_faccessat, AT_FDCWD, "/dev/shm/n1",
			   F_OK, 0, 0, 0), TAWC_ENOENT);
	long b = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/n3", O_RDWR,
			0, 0, 0);
	test_true(b >= 0);
	char buf[4] = { 0 };
	test_int_eq(pread((int)b, buf, 3, 0), 3);
	test_str_eq(buf, "abc");
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/n3",
			   0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/n3",
			   0, 0, 0, 0), TAWC_ENOENT);
	test_int_eq(pread((int)a, buf, 3, 0), 3);
	test_int_eq(close((int)a), 0);
	test_int_eq(close((int)b), 0);
	th_teardown(&v);
}

/* Raw syscall: bionic only declares memfd_create from API 30. */
static int test_memfd(const char *name, unsigned int flags)
{
	return (int)syscall(TAWC_SYS_memfd_create, name, flags);
}

/* Guest memfds reopened via /proc/self/fd/<n> (Firefox's HaveMemfd
 * probe and DupReadOnly). Needs /proc in the view. */
test(hosted_proc_fd_ro_reopen_of_guest_memfd_migrates)
{
	th_view v;
	th_setup(&v, "shm-procfd");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	tawcroot_test_raw_hook = deny_memfd_reopen;

	int m = test_memfd("guest", MFD_ALLOW_SEALING);
	test_true(m >= 0);
	test_int_eq(write(m, "xyz", 3), 3);
	test_int_eq(fcntl(m, F_ADD_SEALS, F_SEAL_SHRINK), 0);
	char p[64];
	snprintf(p, sizeof p, "/proc/self/fd/%d", m);
	long r = th_sys(TAWC_SYS_openat, AT_FDCWD, p, O_RDONLY | O_CLOEXEC,
			0, 0, 0);
	test_true(r >= 0);
	test_false(is_memfd(m));
	test_int_eq(fcntl((int)r, F_GETFL) & O_ACCMODE, O_RDONLY);
	char buf[4] = { 0 };
	test_int_eq(pread((int)r, buf, 3, 0), 3);
	test_str_eq(buf, "xyz");
	/* Seals carried over, readable from the RO fd (Firefox's
	 * IsSafeToMap in a child). */
	test_int_eq(th_sys(TAWC_SYS_fcntl, r, F_GET_SEALS, 0, 0, 0, 0),
		    F_SEAL_SHRINK);
	test_int_eq(close((int)r), 0);
	test_int_eq(close(m), 0);

	/* Without MFD_ALLOW_SEALING the memfd starts F_SEAL_SEAL'd. */
	m = test_memfd("noseal", 0);
	test_true(m >= 0);
	snprintf(p, sizeof p, "/proc/self/fd/%d", m);
	r = th_sys(TAWC_SYS_openat, AT_FDCWD, p, O_RDONLY, 0, 0, 0);
	test_true(r >= 0);
	test_int_eq(th_sys(TAWC_SYS_fcntl, m, F_GET_SEALS, 0, 0, 0, 0),
		    F_SEAL_SEAL);
	test_int_eq(close((int)r), 0);
	test_int_eq(close(m), 0);

	/* Mapped: stays a memfd, the denial reaches the guest. */
	m = test_memfd("mapped", MFD_ALLOW_SEALING);
	test_true(m >= 0);
	test_int_eq(ftruncate(m, 4096), 0);
	void *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, m, 0);
	test_true(map != MAP_FAILED);
	snprintf(p, sizeof p, "/proc/self/fd/%d", m);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, p, O_RDONLY, 0, 0, 0),
		    TAWC_EACCES);
	test_true(is_memfd(m));
	test_int_eq(munmap(map, 4096), 0);
	test_int_eq(close(m), 0);

	/* Plain files: seal fcntls pass through to the kernel. */
	int f = open("/dev/null", O_RDONLY);
	test_true(f >= 0);
	test_int_eq(th_sys(TAWC_SYS_fcntl, f, F_GET_SEALS, 0, 0, 0, 0),
		    TAWC_EINVAL);
	test_int_eq(close(f), 0);
	th_teardown(&v);
}

/* Arch ships `/` 0555: O_TMPFILE in the rootfs root is EACCES for the
 * owner, so the migrated file must come from the store's tmp/. */
test(hosted_proc_fd_ro_reopen_migrates_under_readonly_root)
{
	th_view v;
	th_setup(&v, "shm-ro-root");
	store_setup(&v);
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	tawcroot_test_raw_hook = deny_memfd_reopen;
	test_int_eq(chmod(v.root, 0555), 0);

	int m = test_memfd("guest", MFD_ALLOW_SEALING);
	test_true(m >= 0);
	test_int_eq(fcntl(m, F_ADD_SEALS, F_SEAL_SHRINK), 0);
	char p[64];
	snprintf(p, sizeof p, "/proc/self/fd/%d", m);
	long r = th_sys(TAWC_SYS_openat, AT_FDCWD, p, O_RDONLY | O_CLOEXEC,
			0, 0, 0);
	test_true(r >= 0);
	test_false(is_memfd(m));
	test_int_eq(th_sys(TAWC_SYS_fcntl, r, F_GET_SEALS, 0, 0, 0, 0),
		    F_SEAL_SHRINK);
	test_int_eq(close((int)r), 0);
	test_int_eq(close(m), 0);

	tawcroot_test_raw_hook = NULL;
	test_int_eq(chmod(v.root, 0755), 0);
	store_teardown();
	th_teardown(&v);
}

/* A write to the segment while it is copied to the file (here: during
 * the copy's first pwrite) must not be lost: the migration notices the
 * change and leaves the segment as it was. */
static int g_seg_fd = -1, g_wrote;
static bool write_during_copy(long nr, const long args[6], long *ret)
{
	if (deny_memfd_reopen(nr, args, ret)) return true;
	if (nr == TAWC_SYS_pwrite64 && !g_wrote && g_seg_fd >= 0) {
		g_wrote = 1;
		/* A sleep so the write's mtime differs from the copy's. */
		usleep(20000);
		(void)!pwrite(g_seg_fd, "b", 1, 1);
	}
	return false;
}

test(hosted_shm_ro_reopen_aborts_if_written_during_copy)
{
	th_view v;
	th_setup(&v, "shm-race");
	long a = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/rc",
			O_RDWR | O_CREAT | O_EXCL, 0600, 0, 0);
	test_true(a >= 0);
	test_int_eq(write((int)a, "a", 1), 1);
	g_seg_fd = (int)a;
	g_wrote = 0;
	tawcroot_test_raw_hook = write_during_copy;
	long b = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev/shm/rc", O_RDONLY,
			0, 0, 0);
	tawcroot_test_raw_hook = deny_memfd_reopen;
	test_true(b >= 0);
	test_int_eq(g_wrote, 1);
	test_true(is_memfd((int)a));
	char buf[2] = { 0 };
	test_int_eq(pread((int)b, buf, 2, 0), 2);
	test_true(buf[0] == 'a' && buf[1] == 'b');
	g_seg_fd = -1;
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/rc",
			   0, 0, 0, 0), 0);
	test_int_eq(close((int)a), 0);
	test_int_eq(close((int)b), 0);
	th_teardown(&v);
}

/* /dev/shm names are recognised by what a path resolves to: through a
 * link (Debian's /run/shm), relative, or with dots. */
test(hosted_shm_every_spelling)
{
	th_view v;
	th_setup(&v, "shm-spell");
	test_int_eq(tawcroot_path_add_bind("/dev", "/dev", 0), 0);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/dev/shm", AT_FDCWD,
			   "/run/shm", 0, 0, 0), 0);
	long a = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/shm/tw-spell",
			O_RDWR | O_CREAT | O_EXCL, 0600, 0, 0);
	test_true(a >= 0);
	test_true(is_memfd((int)a));
	test_int_eq(write((int)a, "abc", 3), 3);

	test_int_eq(th_sys(TAWC_SYS_chdir, "/dev", 0, 0, 0, 0, 0), 0);
	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/dev",
			  O_PATH | O_DIRECTORY, 0, 0, 0);
	test_true(dfd >= 0);
	const struct { int dirfd; const char *path; } T[] = {
		{ AT_FDCWD, "/dev/shm/tw-spell" },
		{ AT_FDCWD, "//dev/./shm//tw-spell" },
		{ AT_FDCWD, "/etc/../dev/shm/tw-spell" },
		{ AT_FDCWD, "/run/shm/tw-spell" },
		{ AT_FDCWD, "shm/tw-spell" },
		{ (int)dfd, "shm/tw-spell" },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		struct stat st;
		test_int_eq(th_sys(TAWC_SYS_fstatat, T[i].dirfd, T[i].path, &st,
				   0, 0, 0), 0);
		test_int_eq((long)st.st_size, 3);
	}
	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/shm/.", &st,
			   0, 0, 0), 0);
	test_int_eq((long)(st.st_mode & 07777u), 01777);
	test_int_eq(th_sys(TAWC_SYS_renameat2, dfd, "shm/tw-spell", AT_FDCWD,
			   "/run/shm/tw-spell2", 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/tw-spell2", 0,
			   0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/shm/tw-spell2",
			   &st, 0, 0, 0), TAWC_ENOENT);
	test_int_eq(close((int)a), 0);
	test_int_eq(close((int)dfd), 0);
	test_int_eq(chdir("/"), 0);
	th_teardown(&v);
}
