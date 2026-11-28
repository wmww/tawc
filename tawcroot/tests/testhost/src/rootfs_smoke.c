/* Rootfs smoke: guest syscalls through the real trap path.
 *
 * `tawcroot-testhost -r ROOTFS [-b SRC:DST[:ro]]...` runs the production
 * supervisor init and filter install, then runs each case below in its
 * own forked child. Every g() syscall issues from this file, outside the
 * stub allowlist, so it traps into the SIGSYS handler. The fixture is
 * built by tests/handler/test_rootfs_smoke.c, which also stacks the
 * Android-shape outer filters (androidfilter/wrap.c) under some runs.
 *
 * Handler logic belongs in tests/hosted. A case earns its place here by
 * needing the real trap (SIGSYS delivery, ucontext masks, real unmapped
 * guest pointers, threads) or by driving a handler family's own host
 * syscalls under the outer filters.
 *
 * Output on stderr: "  [ok ] case: label", "  [FAIL] case: label" (with
 * "    rv = N" below) and "  [skip] case: label (reason)". */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <linux/stat.h>
#include <sys/stat.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "filter.h"
#include "io.h"
#include "path.h"
#include "raw_sys.h"
#include "rootfs_smoke.h"
#include "supervisor.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"

#if defined(__x86_64__)
# define INLINE_SYS6(num, a, b, c, d, e, f, rv)                          \
	do {                                                              \
		register long _a __asm__("rdi") = (long)(a);              \
		register long _b __asm__("rsi") = (long)(b);              \
		register long _c __asm__("rdx") = (long)(c);              \
		register long _d __asm__("r10") = (long)(d);              \
		register long _e __asm__("r8")  = (long)(e);              \
		register long _f __asm__("r9")  = (long)(f);              \
		long _rv;                                                  \
		__asm__ __volatile__ ("syscall"                            \
			: "=a"(_rv)                                        \
			: "0"((long)(num)), "r"(_a), "r"(_b), "r"(_c),     \
			  "r"(_d), "r"(_e), "r"(_f)                        \
			: "rcx", "r11", "memory");                         \
		(rv) = _rv;                                                \
	} while (0)
# define NR_clone 56
# define NR_wait4 61
#elif defined(__aarch64__)
# define INLINE_SYS6(num, a, b, c, d, e, f, rv)                          \
	do {                                                              \
		register long _x8 __asm__("x8") = (long)(num);            \
		register long _x0 __asm__("x0") = (long)(a);              \
		register long _x1 __asm__("x1") = (long)(b);              \
		register long _x2 __asm__("x2") = (long)(c);              \
		register long _x3 __asm__("x3") = (long)(d);              \
		register long _x4 __asm__("x4") = (long)(e);              \
		register long _x5 __asm__("x5") = (long)(f);              \
		__asm__ __volatile__ ("svc #0"                             \
			: "+r"(_x0)                                        \
			: "r"(_x8), "r"(_x1), "r"(_x2), "r"(_x3),          \
			  "r"(_x4), "r"(_x5)                               \
			: "memory");                                       \
		(rv) = _x0;                                                \
	} while (0)
# define NR_clone 220
# define NR_wait4 260
#else
# error "unsupported arch"
#endif

/* Guest syscall: G(nr, args...), missing args are 0. */
__attribute__((noinline))
static long g6(long nr, long a, long b, long c, long d, long e, long f)
{
	long rv;
	INLINE_SYS6(nr, a, b, c, d, e, f, rv);
	return rv;
}
#define G(...) G_(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0)
#define G_(nr, a, b, c, d, e, f, ...) \
	g6((long)(nr), (long)(a), (long)(b), (long)(c), (long)(d), \
	   (long)(e), (long)(f))

/* Stub-IP (untrapped) syscall, same zero fill. */
#define RAW(...) RAW_(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0)
#define RAW_(nr, a, b, c, d, e, f, ...) \
	tawcroot_raw_syscall((long)(nr), (long)(a), (long)(b), (long)(c), \
			     (long)(d), (long)(e), (long)(f))

#define SIGSYS_BIT  (1ULL << (31 - 1))
#define SIGUSR1_BIT (1ULL << (10 - 1))
#define BASE        TAWCROOT_RESERVED_FD_BASE

/* ----- reporting --------------------------------------------------- */

static const char *cur_case = "setup";
static int fails;
/* Real euid before the filter: rooted adbd runs us as real root, where
 * a virtual identity drop cannot produce real permission errors. */
static bool real_root;

static void step(const char *label, int ok, int show_rv, long rv)
{
	tawc_io_str(ok ? "  [ok ] " : "  [FAIL] ");
	tawc_io_str(cur_case);
	tawc_io_str(": ");
	tawc_io_str(label);
	tawc_io_str("\n");
	if (!ok) {
		fails++;
		if (show_rv) tawc_io_kv_dec("    rv", rv);
	}
}
static void check(const char *label, int ok) { step(label, ok, 0, 0); }
static long expect(const char *label, long rv, long want)
{
	step(label, rv == want, 1, rv);
	return rv;
}
static long expect_fd(const char *label, long rv)
{
	step(label, rv >= 0, 1, rv);
	return rv;
}
static void skip(const char *label, const char *reason)
{
	tawc_io_str("  [skip] ");
	tawc_io_str(cur_case);
	tawc_io_str(": ");
	tawc_io_str(label);
	tawc_io_str(" (");
	tawc_io_str(reason);
	tawc_io_str(")\n");
}

/* ----- helpers ----------------------------------------------------- */

static long gopen(const char *path, int flags)
{
	return G(TAWC_SYS_openat, AT_FDCWD, path, flags, 0644);
}

static int is_mode(const char *path, int flags, unsigned fmt)
{
	struct stat st;
	return G(TAWC_SYS_fstatat, AT_FDCWD, path, &st, flags) == 0 &&
	       (st.st_mode & S_IFMT) == fmt;
}

/* Read fd from offset 0; true if its content starts with `want`. */
static int content_is(long fd, const char *want)
{
	char buf[64];
	if (fd < 0) return 0;
	long n = tawc_pread64((int)fd, buf, sizeof buf - 1, 0);
	if (n < 0) return 0;
	buf[n] = 0;
	return tawc_starts_with(buf, want);
}

/* Open `path`, check its content, close. */
static void expect_content(const char *label, const char *path,
			   const char *want)
{
	long fd = gopen(path, O_RDONLY);
	step(label, content_is(fd, want), 1, fd);
	if (fd >= 0) tawc_close((int)fd);
}

static int fd_is_memfd(long fd, const char *name)
{
	char p[32], link[96];
	size_t n = 0;
	tawc_str_append(p, sizeof p, &n, "/proc/self/fd/");
	tawc_str_append_dec(p, sizeof p, &n, fd);
	long ln = tawc_readlinkat(AT_FDCWD, p, link, sizeof link - 1);
	if (ln <= 0) return 0;
	link[ln] = 0;
	return tawc_starts_with(link, "/memfd:") &&
	       tawc_starts_with(link + 7, name);
}

static int contains(const char *hay, size_t n, const char *needle)
{
	size_t k = tawc_strlen(needle);
	for (size_t i = 0; k && i + k <= n; i++)
		if (memcmp(hay + i, needle, k) == 0) return 1;
	return 0;
}

/* ----- cases ------------------------------------------------------- */

/* Identity getters/setters through the trap; the rule matrix is
 * tests/unit/test_identity.c. */
static void case_identity(void)
{
	expect("getuid -> 0", G(TAWC_SYS_getuid), 0);
	expect("geteuid -> 0", G(TAWC_SYS_geteuid), 0);
	expect("getgid -> 0", G(TAWC_SYS_getgid), 0);
	expect("getegid -> 0", G(TAWC_SYS_getegid), 0);
	expect("getgroups(0) -> 1 (shadow {0})", G(TAWC_SYS_getgroups), 1);
	/* The host denies chmod of root-owned /dev/null; virtual root
	 * swallows it, a dropped identity sees it. */
	expect("root fchmodat(/dev/null) -> 0",
	       G(TAWC_SYS_fchmodat, AT_FDCWD, "/dev/null", 0666), 0);

	expect("setresgid(994) -> 0", G(TAWC_SYS_setresgid, 994, 994, 994), 0);
	expect("setresuid(994) -> 0", G(TAWC_SYS_setresuid, 994, 994, 994), 0);
	unsigned r = 1, e = 1, s = 1;
	long rv = G(TAWC_SYS_getresuid, &r, &e, &s);
	check("getresuid copies out 994 x3",
	      rv == 0 && r == 994 && e == 994 && s == 994);
	expect("getegid -> 994", G(TAWC_SYS_getegid), 994);
	expect("setuid(0) after drop -> EPERM", G(TAWC_SYS_setuid, 0),
	       TAWC_EPERM);
	if (real_root) {
		skip("dropped fchmodat(/dev/null) -> EPERM/EACCES",
		     "real euid 0: the drop is virtual-only");
	} else {
		rv = G(TAWC_SYS_fchmodat, AT_FDCWD, "/dev/null", 0666);
		step("dropped fchmodat(/dev/null) -> EPERM/EACCES",
		     rv == TAWC_EPERM || rv == TAWC_EACCES, 1, rv);
	}
}

/* openat translation, containment and EFAULT on real bad pointers. */
static void case_open(void)
{
	expect_content("openat(/etc/probe) reads the rootfs file",
		       "/etc/probe", "hello-from-rootfs");
	expect_content("/lib/probe.so via the memoized /lib link",
		       "/lib/probe.so", "libprobe-data");
	expect_content("/lib64/probe.txt routes to the bind src",
		       "/lib64/probe.txt", "from-bind-src");
	expect("openat(NULL) -> EFAULT",
	       G(TAWC_SYS_openat, AT_FDCWD, 0, O_RDONLY), TAWC_EFAULT);
	expect("openat(unmapped) -> EFAULT",
	       G(TAWC_SYS_openat, AT_FDCWD, 0x1000, O_RDONLY), TAWC_EFAULT);
	expect("openat(missing) -> ENOENT", gopen("/etc/nope", O_RDONLY),
	       TAWC_ENOENT);
	expect("/../../etc/passwd clamps -> ENOENT",
	       gopen("/../../etc/passwd", O_RDONLY), TAWC_ENOENT);
	expect("abs symlink to /etc/passwd clamps -> ENOENT",
	       gopen("/etc/host-secret", O_RDONLY), TAWC_ENOENT);
	expect("openat(reserved dirfd, rel) -> EBADF",
	       G(TAWC_SYS_openat, tawcroot_rootfs_fd, "etc/probe", O_RDONLY),
	       TAWC_EBADF);
	struct stat st;
	expect("fstatat(reserved dirfd, abs) -> 0",
	       G(TAWC_SYS_fstatat, tawcroot_rootfs_fd, "/etc/probe", &st, 0), 0);
	expect("fstatat(path, unmapped *st) -> EFAULT",
	       G(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe", 0x1000, 0),
	       TAWC_EFAULT);
	expect("statx(path, unmapped *stx) -> EFAULT",
	       G(TAWC_SYS_statx, AT_FDCWD, "/etc/probe", 0, STATX_BASIC_STATS,
		 0x1000), TAWC_EFAULT);
	unsigned long long how[3] = { 0, 0, 0 };
	expect("openat2 -> ENOSYS",
	       G(TAWC_SYS_openat2, AT_FDCWD, "/etc/probe", how, sizeof how),
	       TAWC_ENOSYS);
	expect("fchmodat2 -> ENOSYS",
	       G(TAWC_SYS_fchmodat2, AT_FDCWD, "/etc/probe", 0644), TAWC_ENOSYS);
}

/* stat/statx decoration and shapes. The nostatx run repeats these with
 * tawcroot's own statx ENOSYS'd, so they ride the newfstatat fallback. */
static void case_stat(void)
{
	struct stat st;
	st.st_uid = 99;
	long rv = G(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe", &st, 0);
	check("fstatat -> uid/gid 0", rv == 0 && st.st_uid == 0 && st.st_gid == 0);
	long fd = gopen("/etc/probe", O_RDONLY);
	struct stat fst;
	fst.st_uid = 99;
	rv = G(TAWC_SYS_fstat, fd, &fst);
	check("fstat(fd) -> uid 0", rv == 0 && fst.st_uid == 0);
	fst.st_uid = 99;
	rv = G(TAWC_SYS_fstatat, fd, "", &fst, AT_EMPTY_PATH);
	check("fstatat(fd, \"\", AT_EMPTY_PATH) -> uid 0",
	      rv == 0 && fst.st_uid == 0 && fst.st_ino == st.st_ino);
	expect("fstat(reserved fd) -> EBADF",
	       G(TAWC_SYS_fstat, tawcroot_rootfs_fd, &fst), TAWC_EBADF);
	check("lstat(/lib) -> S_IFLNK", is_mode("/lib", AT_SYMLINK_NOFOLLOW, S_IFLNK));
	check("stat(/lib) -> S_IFDIR", is_mode("/lib", 0, S_IFDIR));

	struct statx sx;
	const unsigned basic = STATX_BASIC_STATS;
	rv = G(TAWC_SYS_statx, AT_FDCWD, "/etc/probe", 0, basic, &sx);
	check("statx matches fstatat, uid 0",
	      rv == 0 && (sx.stx_mask & basic) == basic && sx.stx_uid == 0 &&
	      sx.stx_gid == 0 && sx.stx_size == (uint64_t)st.st_size &&
	      sx.stx_ino == (uint64_t)st.st_ino &&
	      sx.stx_mode == (uint16_t)st.st_mode &&
	      sx.stx_nlink == (uint32_t)st.st_nlink &&
	      TAWC_MKDEV(sx.stx_dev_major, sx.stx_dev_minor) ==
		      (unsigned long)st.st_dev &&
	      sx.stx_mtime.tv_sec == (int64_t)st.st_mtim.tv_sec &&
	      sx.stx_mtime.tv_nsec == (uint32_t)st.st_mtim.tv_nsec);
	rv = G(TAWC_SYS_statx, fd, "", AT_EMPTY_PATH, basic, &sx);
	check("statx(fd, \"\", AT_EMPTY_PATH) -> the file",
	      rv == 0 && sx.stx_ino == (uint64_t)st.st_ino);
	tawc_close((int)fd);
	rv = G(TAWC_SYS_statx, AT_FDCWD, "/lib", AT_SYMLINK_NOFOLLOW, basic, &sx);
	check("statx(/lib, NOFOLLOW) -> S_IFLNK", rv == 0 && S_ISLNK(sx.stx_mode));
	rv = G(TAWC_SYS_statx, AT_FDCWD, "/etc/probe", 0, basic | STATX_MNT_ID, &sx);
	check("statx(STATX_MNT_ID) -> mount id",
	      rv == 0 && (sx.stx_mask & STATX_MNT_ID) && sx.stx_mnt_id != 0);
	rv = G(TAWC_SYS_statx, AT_FDCWD, "/proc/uptime", 0, basic, &sx);
	check("statx(/proc/uptime shadow) -> file", rv == 0 && S_ISREG(sx.stx_mode));
	expect("statx(AT_STATX_SYNC_TYPE) -> EINVAL",
	       G(TAWC_SYS_statx, AT_FDCWD, "/etc/probe", AT_STATX_SYNC_TYPE,
		 basic, &sx), TAWC_EINVAL);

	char sb[128];
	expect("statfs(/etc/probe) -> 0", G(TAWC_SYS_statfs, "/etc/probe", sb), 0);
	expect("faccessat(R_OK) -> 0",
	       G(TAWC_SYS_faccessat, AT_FDCWD, "/etc/probe", 4), 0);
	/* Outer-trapped under androidfilter: the handler must not
	 * re-issue NR 439. Kernels < 5.8 lack it. */
	rv = G(TAWC_SYS_faccessat2, AT_FDCWD, "/etc/probe", 4, 0);
	if (rv == TAWC_ENOSYS)
		skip("faccessat2(R_OK) -> 0", "kernel < 5.8");
	else
		expect("faccessat2(R_OK) -> 0", rv, 0);
	char xb[64];
	rv = G(TAWC_SYS_getxattr, "/etc/probe", "user.tawcroot.test", xb, sizeof xb);
	step("getxattr(unset) -> ENODATA/EOPNOTSUPP",
	     rv == TAWC_ENODATA || rv == TAWC_EOPNOTSUPP, 1, rv);
}

/* chdir/fchdir/getcwd keep the kernel cwd; reverse translation maps it
 * back, including through a bind. */
static void case_cwd(void)
{
	char buf[64];
	expect("chdir(/) -> 0", G(TAWC_SYS_chdir, "/"), 0);
	long rv = G(TAWC_SYS_getcwd, buf, sizeof buf);
	check("getcwd -> \"/\"", rv == 2 && tawc_streq(buf, "/"));
	long fd = expect_fd("relative openat(etc/probe)", gopen("etc/probe", O_RDONLY));
	if (fd >= 0) tawc_close((int)fd);
	expect("getcwd(unmapped) -> EFAULT", G(TAWC_SYS_getcwd, 0x1000, 256),
	       TAWC_EFAULT);

	expect("chdir(/lib64) (bind dst) -> 0", G(TAWC_SYS_chdir, "/lib64"), 0);
	rv = G(TAWC_SYS_getcwd, buf, sizeof buf);
	check("getcwd in bind -> \"/lib64\"", rv == 7 && tawc_streq(buf, "/lib64"));
	expect_content("relative open in bind reads bind src", "probe.txt",
		       "from-bind-src");

	expect("fchdir(reserved fd) -> EBADF",
	       G(TAWC_SYS_fchdir, tawcroot_rootfs_fd), TAWC_EBADF);
	long dfd = gopen("/etc", O_RDONLY | O_DIRECTORY);
	expect("fchdir(/etc fd) -> 0", G(TAWC_SYS_fchdir, dfd), 0);
	tawc_close((int)dfd);
	rv = G(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/cwd", buf, sizeof buf);
	check("readlink(/proc/self/cwd) -> \"/etc\"",
	      rv == 4 && memcmp(buf, "/etc", 4) == 0);
}

/* Namespace and metadata writes; each handler's host syscalls also run
 * under the outer filters here. Names live under /run. */
static void case_write(void)
{
	struct stat st;
	expect("mkdirat(/run/d) -> 0", G(TAWC_SYS_mkdirat, AT_FDCWD, "/run/d", 0755), 0);
	expect("renameat2(/run/d, /run/e) -> 0",
	       G(TAWC_SYS_renameat2, AT_FDCWD, "/run/d", AT_FDCWD, "/run/e", 0), 0);
	expect("old name gone -> ENOENT",
	       G(TAWC_SYS_fstatat, AT_FDCWD, "/run/d", &st, 0), TAWC_ENOENT);
	expect("rmdir(/run/e) -> 0",
	       G(TAWC_SYS_unlinkat, AT_FDCWD, "/run/e", AT_REMOVEDIR), 0);
	expect("renameat2 escape source clamps -> ENOENT",
	       G(TAWC_SYS_renameat2, AT_FDCWD, "/../../etc/passwd", AT_FDCWD,
		 "/run/x", 0), TAWC_ENOENT);

	char buf[32];
	expect("symlinkat(etc/probe, /run/l) -> 0",
	       G(TAWC_SYS_symlinkat, "etc/probe", AT_FDCWD, "/run/l"), 0);
	long rv = G(TAWC_SYS_readlinkat, AT_FDCWD, "/run/l", buf, sizeof buf);
	check("readlinkat(/run/l) -> \"etc/probe\"",
	      rv == 9 && memcmp(buf, "etc/probe", 9) == 0);
	long fd = gopen("/run/l", O_PATH | O_NOFOLLOW);
	rv = G(TAWC_SYS_fstatat, fd, "", &st, AT_EMPTY_PATH);
	check("O_PATH|O_NOFOLLOW fd is the link",
	      fd >= 0 && rv == 0 && S_ISLNK(st.st_mode));
	if (fd >= 0) tawc_close((int)fd);
	expect("unlinkat(/run/l) -> 0", G(TAWC_SYS_unlinkat, AT_FDCWD, "/run/l", 0), 0);

	fd = expect_fd("openat(/run/f, O_CREAT)", gopen("/run/f", O_CREAT | O_RDWR));
	check("write 14 bytes", tawc_write((int)fd, "hello-truncate", 14) == 14);
	tawc_close((int)fd);
	expect("truncate(/run/f, 5) -> 0", G(TAWC_SYS_truncate, "/run/f", 5), 0);
	rv = G(TAWC_SYS_fstatat, AT_FDCWD, "/run/f", &st, 0);
	check("size is 5", rv == 0 && st.st_size == 5);
	struct { long s, ns; } ts[2] = { { 1234567891, 0 }, { 1234567891, 0 } };
	expect("utimensat(/run/f) -> 0", G(TAWC_SYS_utimensat, AT_FDCWD, "/run/f", ts, 0), 0);
	rv = G(TAWC_SYS_fstatat, AT_FDCWD, "/run/f", &st, 0);
	check("mtime applied", rv == 0 && (long)st.st_mtime == 1234567891);

	/* git's publish idiom: link(tmp, final), unlink(tmp). On device
	 * the shell domain denies link(2), so this is the store path. */
	expect("linkat(/run/f, /run/g) -> 0",
	       G(TAWC_SYS_linkat, AT_FDCWD, "/run/f", AT_FDCWD, "/run/g", 0), 0);
	expect("linkat onto existing -> EEXIST",
	       G(TAWC_SYS_linkat, AT_FDCWD, "/run/f", AT_FDCWD, "/run/g", 0),
	       TAWC_EEXIST);
	expect("unlink(/run/f) -> 0", G(TAWC_SYS_unlinkat, AT_FDCWD, "/run/f", 0), 0);
	expect_content("data survives at /run/g", "/run/g", "hello");
	expect("unlink(/run/g) -> 0", G(TAWC_SYS_unlinkat, AT_FDCWD, "/run/g", 0), 0);

	expect("unlink(/) -> EISDIR", G(TAWC_SYS_unlinkat, AT_FDCWD, "/", 0), TAWC_EISDIR);
	expect("rmdir(/) -> EBUSY",
	       G(TAWC_SYS_unlinkat, AT_FDCWD, "/", AT_REMOVEDIR), TAWC_EBUSY);

	expect("fchownat(0, 0) -> 0 (fake root)",
	       G(TAWC_SYS_fchownat, AT_FDCWD, "/etc/probe", 0, 0, 0), 0);
	expect("fchownat(missing) -> ENOENT",
	       G(TAWC_SYS_fchownat, AT_FDCWD, "/nope", 0, 0, 0), TAWC_ENOENT);
	fd = gopen("/etc/probe", O_RDONLY);
	expect("fchown(fd) -> 0 (fake root)", G(TAWC_SYS_fchown, fd, 0, 0), 0);
	tawc_close((int)fd);
	expect("fchown(-1) -> EBADF", G(TAWC_SYS_fchown, -1, 0, 0), TAWC_EBADF);
	expect("fchmodat(/etc/probe, 0604) -> 0",
	       G(TAWC_SYS_fchmodat, AT_FDCWD, "/etc/probe", 0604), 0);
	rv = G(TAWC_SYS_fstatat, AT_FDCWD, "/etc/probe", &st, 0);
	check("mode really 0604", rv == 0 && (st.st_mode & 07777) == 0604);
	expect("restore 0644", G(TAWC_SYS_fchmodat, AT_FDCWD, "/etc/probe", 0644), 0);

	/* Host refuses device nodes (no CAP_MKNOD / SELinux): fake root
	 * gets a placeholder; real root a real node. */
	expect("mknodat(chr 1:3) -> 0",
	       G(TAWC_SYS_mknodat, AT_FDCWD, "/run/chr", S_IFCHR | 0644, (1 << 8) | 3), 0);
	check("node exists",
	      is_mode("/run/chr", 0, real_root ? S_IFCHR : S_IFREG));
	expect("unlink(/run/chr) -> 0", G(TAWC_SYS_unlinkat, AT_FDCWD, "/run/chr", 0), 0);
#if !defined(__ANDROID__)
	expect("mknodat(FIFO) -> 0",
	       G(TAWC_SYS_mknodat, AT_FDCWD, "/run/fifo", S_IFIFO | 0644, 0), 0);
	check("FIFO exists", is_mode("/run/fifo", 0, S_IFIFO));
	expect("unlink(/run/fifo) -> 0", G(TAWC_SYS_unlinkat, AT_FDCWD, "/run/fifo", 0), 0);
#endif

	long ifd = expect_fd("inotify_init1 -> fd", G(TAWC_SYS_inotify_init1, O_CLOEXEC));
	expect_fd("inotify_add_watch(/etc/probe) -> wd",
		  G(TAWC_SYS_inotify_add_watch, ifd, "/etc/probe", 0x8));
	expect("inotify_add_watch(missing) -> ENOENT",
	       G(TAWC_SYS_inotify_add_watch, ifd, "/nope", 0x8), TAWC_ENOENT);
	tawc_close((int)ifd);

	expect("socket(NETLINK_AUDIT) -> EPROTONOSUPPORT",
	       G(TAWC_SYS_socket, 16, 3, 9), TAWC_EPROTONOSUPPORT);
	fd = expect_fd("socket(AF_UNIX) passes through",
		       G(TAWC_SYS_socket, 1, 1 | O_CLOEXEC, 0));
	if (fd >= 0) tawc_close((int)fd);
}

#if defined(__x86_64__)
/* lp64 legacy NRs: the legacy androidfilter run outer-traps most of
 * them; the handlers route each through its *at sibling. */
static void case_legacy(void)
{
	struct stat st;
	st.st_uid = 99;
	long rv = G(TAWC_SYS_stat, "/etc/probe", &st);
	check("stat -> 0, uid 0", rv == 0 && st.st_uid == 0);
	check("lstat(/lib) -> S_IFLNK",
	      G(TAWC_SYS_lstat, "/lib", &st) == 0 && S_ISLNK(st.st_mode));
	expect("stat(path, unmapped) -> EFAULT",
	       G(TAWC_SYS_stat, "/etc/probe", 0x1000), TAWC_EFAULT);
	expect("access(R_OK) -> 0", G(TAWC_SYS_access, "/etc/probe", 4), 0);
	long fd = expect_fd("open(/etc/probe)", G(TAWC_SYS_open, "/etc/probe", O_RDONLY));
	check("open reads the rootfs file", content_is(fd, "hello-from-rootfs"));
	if (fd >= 0) tawc_close((int)fd);
	expect("dup2(0, reserved fd) -> EBADF",
	       G(TAWC_SYS_dup2, 0, tawcroot_rootfs_fd), TAWC_EBADF);

	expect("mkdir(/run/ld) -> 0", G(TAWC_SYS_mkdir, "/run/ld", 0755), 0);
	expect("rmdir(/run/ld) -> 0", G(TAWC_SYS_rmdir, "/run/ld"), 0);
	fd = expect_fd("creat(/run/lc) -> fd", G(TAWC_SYS_creat, "/run/lc", 0644));
	if (fd >= 0) tawc_close((int)fd);
	expect("link(/run/lc, /run/ll) -> 0", G(TAWC_SYS_link, "/run/lc", "/run/ll"), 0);
	expect("rename(/run/ll, /run/lr) -> 0", G(TAWC_SYS_rename, "/run/ll", "/run/lr"), 0);
	expect("unlink(/run/lr) -> 0", G(TAWC_SYS_unlink, "/run/lr"), 0);
	expect("symlink(lc, /run/ls) -> 0", G(TAWC_SYS_symlink, "lc", "/run/ls"), 0);
	char buf[64];
	expect("readlink(/run/ls) -> 2", G(TAWC_SYS_readlink, "/run/ls", buf, sizeof buf), 2);
	expect("unlink(/run/ls) -> 0", G(TAWC_SYS_unlink, "/run/ls"), 0);

	long ut[2] = { 1000, 2000 };
	expect("utime -> 0", G(TAWC_SYS_utime, "/run/lc", ut), 0);
	check("utime set mtime 2000",
	      G(TAWC_SYS_stat, "/run/lc", &st) == 0 && st.st_mtime == 2000);
	long tv_bad[4] = { 0, 1000000, 0, 0 };
	expect("utimes(usec = 1e6) -> EINVAL",
	       G(TAWC_SYS_utimes, "/run/lc", tv_bad), TAWC_EINVAL);
	long tv[4] = { 5000, 0, 6000, 0 };
	expect("futimesat -> 0", G(TAWC_SYS_futimesat, AT_FDCWD, "/run/lc", tv), 0);
	check("futimesat set mtime 6000",
	      G(TAWC_SYS_stat, "/run/lc", &st) == 0 && st.st_mtime == 6000);
	expect("unlink(/run/lc) -> 0", G(TAWC_SYS_unlink, "/run/lc"), 0);
# if !defined(__ANDROID__)
	expect("mknod(FIFO) -> 0", G(TAWC_SYS_mknod, "/run/lf", S_IFIFO | 0644, 0), 0);
	expect("unlink(/run/lf) -> 0", G(TAWC_SYS_unlink, "/run/lf"), 0);
# endif

	tawcroot_set_guest_exe_path("/usr/bin/legacy-guest");
	rv = G(TAWC_SYS_readlink, "/proc/self/exe", buf, sizeof buf);
	check("readlink(/proc/self/exe) -> guest path",
	      rv == 21 && memcmp(buf, "/usr/bin/legacy-guest", 21) == 0);

	/* epoll_wait (wezterm/mio) routes to epoll_pwait. */
	long ep = expect_fd("epoll_create1 -> fd", G(291, O_CLOEXEC));
	char ev[64];
	expect("epoll_wait(empty, 0) -> 0", G(TAWC_SYS_epoll_wait, ep, ev, 1, 0), 0);
	expect("epoll_wait(bad fd) -> EBADF", G(TAWC_SYS_epoll_wait, -1, ev, 1, 0),
	       TAWC_EBADF);
	tawc_close((int)ep);
}
#endif

#define TCGETS   0x5401L
#define TCGETS2  0x802C542AL
#define TCSETS2  0x402C542BL

/* termios2 ioctls: Android's devpts xperm list lacks them (EACCES;
 * the xperm run models that). The handler falls back to TCGETS/TCSETS
 * and must keep the 36-byte prefix intact either way. */
static void case_ioctl(void)
{
	long fd = gopen("/etc/probe", O_RDONLY);
	int one = 1;
	expect("ioctl(FIONBIO) passes through", G(TAWC_SYS_ioctl, fd, 0x5421, &one), 0);
	long fl = G(TAWC_SYS_fcntl, fd, F_GETFL);
	check("FIONBIO set O_NONBLOCK", fl >= 0 && (fl & O_NONBLOCK));
	unsigned char tb[44];
	expect("TCGETS2(regular file) -> ENOTTY", G(TAWC_SYS_ioctl, fd, TCGETS2, tb), -25);
	tawc_close((int)fd);

	long m = expect_fd("open /dev/ptmx (via /dev bind)", gopen("/dev/ptmx", O_RDWR | O_NOCTTY));
	if (m < 0) return;
	int unlock = 0;
	expect("TIOCSPTLCK -> 0", G(TAWC_SYS_ioctl, m, 0x40045431, &unlock), 0);
	long sl = expect_fd("TIOCGPTPEER -> slave",
			    G(TAWC_SYS_ioctl, m, 0x5441, O_RDWR | O_NOCTTY));
	if (sl < 0) return;
	/* From the stub IP only an outer filter can refuse. */
	unsigned char probe[44];
	int blocked = RAW(TAWC_SYS_ioctl, sl, TCGETS2, (long)probe) == TAWC_EACCES;

	unsigned char t1[36], t2[44], t3[36];
	expect("TCGETS -> 0", G(TAWC_SYS_ioctl, sl, TCGETS, t1), 0);
	memset(t2, 0xAA, sizeof t2);
	expect("TCGETS2 -> 0", G(TAWC_SYS_ioctl, sl, TCGETS2, t2), 0);
	check("TCGETS2 prefix == TCGETS", memcmp(t1, t2, sizeof t1) == 0);
	uint32_t isp, osp;
	memcpy(&isp, t2 + 36, 4);
	memcpy(&osp, t2 + 40, 4);
	if (blocked)
		check("blocked: speed tail zeroed", isp == 0 && osp == 0);
	else
		check("allowed: speed tail is the kernel's", isp > 0 && isp == osp);
	uint32_t lflag;
	memcpy(&lflag, t2 + 12, 4);
	uint32_t noecho = lflag & ~0x8U;
	memcpy(t2 + 12, &noecho, 4);
	expect("TCSETS2(ECHO off) -> 0", G(TAWC_SYS_ioctl, sl, TCSETS2, t2), 0);
	G(TAWC_SYS_ioctl, sl, TCGETS, t3);
	memcpy(&lflag, t3 + 12, 4);
	check("TCSETS2 reached the tty", (lflag & 0x8U) == 0);
	expect("TCGETS2(NULL) -> EFAULT", G(TAWC_SYS_ioctl, sl, TCGETS2, 0), TAWC_EFAULT);
	tawc_close((int)sl);
	tawc_close((int)m);
}

/* Reserved fds are invisible to the guest; close_range is emulated
 * (outer-trapped below API 34, so no raw 436 may escape). */
static void case_fds(void)
{
	expect("close(reserved fd) -> 0 (faked)",
	       G(TAWC_SYS_close, tawcroot_rootfs_fd), 0);
	long hi = G(TAWC_SYS_fcntl, 2, F_DUPFD, BASE + 128);
	check("F_DUPFD(base+128) -> guest fd", hi >= BASE + 128);
	expect("close_range(3, ~0) -> 0", G(TAWC_SYS_close_range, 3, ~0U, 0), 0);
	expect("guest fd above base got closed", G(TAWC_SYS_fcntl, hi, F_GETFD),
	       TAWC_EBADF);
	expect("fcntl(reserved fd) -> EBADF",
	       G(TAWC_SYS_fcntl, tawcroot_rootfs_fd, F_GETFD), TAWC_EBADF);
	expect("dup(reserved fd) -> EBADF",
	       G(TAWC_SYS_dup, tawcroot_rootfs_fd), TAWC_EBADF);
	expect_content("openat still works", "/etc/probe", "hello");

	/* A guest closefrom loop over the reserved range (gpgme, pacman)
	 * must not kill runtime-reserved fds such as a shm segment. */
	long s = gopen("/dev/shm/tawcroot-closefrom", O_RDWR | O_CREAT);
	for (int f = BASE; f < BASE + 64; f++) G(TAWC_SYS_close, f);
	long s2 = expect_fd("shm segment survives closefrom",
			    gopen("/dev/shm/tawcroot-closefrom", O_RDWR));
	expect_content("rootfs fd survives closefrom", "/etc/probe", "hello");
	G(TAWC_SYS_unlinkat, AT_FDCWD, "/dev/shm/tawcroot-closefrom", 0);
	if (s2 >= 0) tawc_close((int)s2);
	if (s >= 0) tawc_close((int)s);
}

/* /dev/shm is emulated in the handler with memfds. */
static void case_shm(void)
{
	const char *n = "/dev/shm/tawcroot-smoke";
	long w = expect_fd("create", gopen(n, O_RDWR | O_CREAT));
	if (w < 0) return;
	expect("ftruncate -> 0", G(TAWC_SYS_ftruncate, w, 16), 0);
	expect("O_CREAT|O_EXCL on existing -> EEXIST",
	       gopen(n, O_RDWR | O_CREAT | O_EXCL), TAWC_EEXIST);
	struct stat st;
	long rv = G(TAWC_SYS_fstatat, AT_FDCWD, n, &st, 0);
	check("stat -> regular, uid 0", rv == 0 && S_ISREG(st.st_mode) && st.st_uid == 0);
	struct statx sx;
	rv = G(TAWC_SYS_statx, AT_FDCWD, n, 0, STATX_BASIC_STATS, &sx);
	check("statx -> regular, uid 0", rv == 0 && S_ISREG(sx.stx_mode) && sx.stx_uid == 0);
	check("/dev/shm is a dir", is_mode("/dev/shm", 0, S_IFDIR));
	expect("faccessat(name) -> 0", G(TAWC_SYS_faccessat, AT_FDCWD, n, 0), 0);

	long ro = gopen(n, O_RDONLY);
	char b = 'x';
	expect("write to O_RDONLY reopen -> EBADF", G(TAWC_SYS_write, ro, &b, 1),
	       TAWC_EBADF);
	long a = gopen(n, O_RDWR), c = gopen(n, O_RDWR);
	G(TAWC_SYS_lseek, a, 8, 0);
	expect("reopens have independent offsets", G(TAWC_SYS_lseek, c, 0, 1), 0);

	expect("unlink -> 0", G(TAWC_SYS_unlinkat, AT_FDCWD, n, 0), 0);
	expect("stat after unlink -> ENOENT",
	       G(TAWC_SYS_fstatat, AT_FDCWD, n, &st, 0), TAWC_ENOENT);
	expect("unlink again -> ENOENT", G(TAWC_SYS_unlinkat, AT_FDCWD, n, 0), TAWC_ENOENT);
	expect("open after unlink -> ENOENT", gopen(n, O_RDWR), TAWC_ENOENT);
	tawc_close((int)ro);
	tawc_close((int)a);
	tawc_close((int)c);
	tawc_close((int)w);
}

/* Guest seccomp is fake-accepted (validation shapes: hosted). The acid
 * test installs kill-everything: if it were real, we'd die. */
static void case_seccomp(void)
{
	struct { uint16_t code; uint8_t jt, jf; uint32_t k; } kill = { 6, 0, 0, 0x80000000u };
	struct { uint16_t len, pad[3]; uint64_t filter; } prog = { 1, { 0 }, (uintptr_t)&kill };
	expect("seccomp(FILTER, NULL) -> EFAULT", G(TAWC_SYS_seccomp, 1, 0, 0), TAWC_EFAULT);
	expect("seccomp(FILTER, kill-all) -> 0", G(TAWC_SYS_seccomp, 1, 0, &prog), 0);
	expect("prctl(PR_SET_SECCOMP, kill-all) -> 0", G(TAWC_SYS_prctl, 22, 2, &prog), 0);
	expect_content("still alive and translating", "/etc/probe", "hello");
	expect("PR_GET_SECCOMP passes through -> 2", G(TAWC_SYS_prctl, 21), 2);
	expect("io_uring_setup -> ENOSYS", G(TAWC_SYS_io_uring_setup, 0, 0), TAWC_ENOSYS);
}

/* The guest may not unhook or block SIGSYS: both round-trip in a shadow
 * while the kernel state (ucontext mask) stays ours. */
static void case_sigsys(void)
{
	struct { void *h; unsigned long f; void *r; uint64_t m; } act, old;
	memset(&act, 0, sizeof act);
	expect("rt_sigaction(SIGSYS, SIG_DFL) -> 0 (shadowed)",
	       G(TAWC_SYS_rt_sigaction, 31, &act, 0, 8), 0);
	memset(&old, 0xff, sizeof old);
	long rv = G(TAWC_SYS_rt_sigaction, 31, 0, &old, 8);
	check("oldact reads the shadow", rv == 0 && old.h == 0 && old.m == 0);
	expect("rt_sigaction(SIGUSR1) passes through",
	       G(TAWC_SYS_rt_sigaction, 10, 0, &old, 8), 0);

	uint64_t set = SIGSYS_BIT | SIGUSR1_BIT, cur = 0;
	expect("sigprocmask(BLOCK, SIGSYS|SIGUSR1) -> 0",
	       G(TAWC_SYS_rt_sigprocmask, 0, &set, 0, 8), 0);
	rv = G(TAWC_SYS_rt_sigprocmask, 0, 0, &cur, 8);
	check("SIGSYS reads blocked (shadow)", rv == 0 && (cur & SIGSYS_BIT));
	check("SIGUSR1 really blocked", rv == 0 && (cur & SIGUSR1_BIT));
	expect_content("trap still fires", "/etc/probe", "hello");

	/* Only the arch's kernel sigaction size may be touched: place it
	 * against a PROT_NONE page. */
	long reg = RAW(TAWC_SYS_mmap, 0, 8192, 3, 0x22, -1, 0);
	RAW(TAWC_SYS_mprotect, reg + 4096, 4096, 0);
	unsigned char *p = (unsigned char *)reg + 4096 - 32;
	memset(p, 0, 32);
	expect("rt_sigaction(act at page end) -> 0", G(TAWC_SYS_rt_sigaction, 31, p, 0, 8), 0);
	expect("rt_sigaction(oldact at page end) -> 0", G(TAWC_SYS_rt_sigaction, 31, 0, p, 8), 0);
}

/* --- per-thread SIGSYS-block shadow under real threads ------------- */

/* Raw clone trampoline: the child runs func(arg) on stack_top and
 * exits only its thread. */
extern long tawcroot_test_clone(int (*func)(void *), void *stack_top,
				void *arg, unsigned long flags);
#if defined(__x86_64__)
__asm__(".text\n.globl tawcroot_test_clone\n.hidden tawcroot_test_clone\n"
	"tawcroot_test_clone:\n"
	"	sub $16, %rsi\n"
	"	mov %rdi, 0(%rsi)\n"
	"	mov %rdx, 8(%rsi)\n"
	"	mov %rcx, %rdi\n"
	"	xor %rdx, %rdx\n"
	"	xor %r10, %r10\n"
	"	xor %r8, %r8\n"
	"	mov $56, %eax\n"
	"	syscall\n"
	"	test %rax, %rax\n"
	"	jnz 1f\n"
	"	pop %rax\n"
	"	pop %rdi\n"
	"	call *%rax\n"
	"	mov %eax, %edi\n"
	"	mov $60, %eax\n"
	"	syscall\n"
	"	ud2\n"
	"1:	ret\n");
#else
__asm__(".text\n.globl tawcroot_test_clone\n.hidden tawcroot_test_clone\n"
	"tawcroot_test_clone:\n"
	"	sub x1, x1, #16\n"
	"	str x0, [x1, #0]\n"
	"	str x2, [x1, #8]\n"
	"	mov x0, x3\n"
	"	mov x2, #0\n"
	"	mov x3, #0\n"
	"	mov x4, #0\n"
	"	mov x8, #220\n"
	"	svc #0\n"
	"	cbz x0, 1f\n"
	"	ret\n"
	"1:	ldr x1, [sp, #0]\n"
	"	ldr x0, [sp, #8]\n"
	"	blr x1\n"
	"	mov x8, #93\n"
	"	svc #0\n"
	"	brk #0\n");
#endif

#define MT_THREADS 8
#define MT_ITERS   200
#define MT_STACK   (128 * 1024)
/* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM: a pthread without TLS/tid. */
#define MT_FLAGS   0x50f00UL

struct mt_state { volatile int done, iters; int err; };
static struct mt_state g_mt[MT_THREADS];

static int mt_worker(void *arg)
{
	struct mt_state *st = arg;
	st->err = 0;
	for (int i = 0; i < MT_ITERS && !st->err; i++) {
		uint64_t set = SIGSYS_BIT, cur = 0;
		int want = i & 1;
		if (G(TAWC_SYS_rt_sigprocmask, want ? 0 : 1, &set, 0, 8) != 0)
			st->err = 1;
		long fd = gopen("/etc/probe", O_RDONLY);
		if (fd < 0) st->err = 2;
		else tawc_close((int)fd);
		if (G(TAWC_SYS_rt_sigprocmask, 0, 0, &cur, 8) != 0 ||
		    !!(cur & SIGSYS_BIT) != want)
			st->err = 3;
		if (!st->err) st->iters = i + 1;
	}
	__atomic_store_n(&st->done, 1, __ATOMIC_RELEASE);
	return 0;
}

static void case_threads(void)
{
	int n = 0;
	for (; n < MT_THREADS; n++) {
		long stk = RAW(TAWC_SYS_mmap, 0, MT_STACK, 3, 0x22, -1, 0);
		if (stk < 0 && stk > -4096) break;
		if (tawcroot_test_clone(mt_worker, (char *)stk + MT_STACK,
					&g_mt[n], MT_FLAGS) <= 0)
			break;
	}
	check("spawned 8 threads", n == MT_THREADS);
	int all = 0;
	for (long spin = 0; spin < 2000000000L && !all; spin++) {
		all = 1;
		for (int i = 0; i < n; i++)
			if (!__atomic_load_n(&g_mt[i].done, __ATOMIC_ACQUIRE))
				all = 0;
	}
	check("threads finished", all);
	int ok = 1;
	for (int i = 0; i < n; i++)
		if (g_mt[i].err || g_mt[i].iters != MT_ITERS) {
			tawc_io_kv_dec("    thread", i);
			tawc_io_kv_dec("    err", g_mt[i].err);
			ok = 0;
		}
	check("each thread's mask shadow round-trips", ok);
}

/* /proc shadows: content is synthesized (unit/hosted cover classify
 * and spellings). */
static void case_proc(void)
{
	char buf[64];
	tawcroot_set_guest_exe_path("/usr/bin/some-guest");
	long rv = G(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/exe", buf, sizeof buf);
	check("readlink(/proc/self/exe) -> guest path",
	      rv == 19 && memcmp(buf, "/usr/bin/some-guest", 19) == 0);

	long pf = gopen("/etc/probe", O_RDONLY);
	long map = RAW(TAWC_SYS_mmap, 0, 4096, 1, 2, pf, 0);
	long mfd = expect_fd("open /proc/self/maps", gopen("/proc/self/maps", O_RDONLY));
	static char maps[16384];
	size_t total = 0;
	for (long n; mfd >= 0 && total + 1 < sizeof maps &&
		     (n = tawc_read((int)mfd, maps + total, sizeof maps - 1 - total)) > 0;)
		total += (size_t)n;
	check("maps shows /etc/probe", contains(maps, total, "/etc/probe"));
	check("maps hides the rootfs host path",
	      !contains(maps, total, tawcroot_rootfs_host_path));
	if (mfd >= 0) tawc_close((int)mfd);
	if (map > 0) RAW(TAWC_SYS_munmap, map, 4096);
	tawc_close((int)pf);

	long o = gopen("/proc/sys/kernel/overflowuid", O_RDONLY);
	check("overflowuid -> memfd \"65534\"",
	      fd_is_memfd(o, "tawcroot-overflowuid") && content_is(o, "65534\n"));
	if (o >= 0) tawc_close((int)o);
	long pci = gopen("/proc/bus/pci/devices", O_RDONLY);
	check("pci/devices -> empty memfd",
	      fd_is_memfd(pci, "tawcroot-pci-devices") && tawc_read((int)pci, buf, 4) == 0);
	if (pci >= 0) tawc_close((int)pci);
}

/* chroot swaps the view in place: reserve the new root, re-anchor
 * binds, rebuild memos. */
static void case_chroot(void)
{
	expect("chroot(/foo/../..) -> 0 (identity)", G(TAWC_SYS_chroot, "/foo/../.."), 0);
	expect_content("/etc/probe still reads", "/etc/probe", "hello-from-rootfs");
	expect_content("/lib memo rebuilt", "/lib/probe.so", "libprobe-data");

	expect("chroot(/usr) -> 0", G(TAWC_SYS_chroot, "/usr"), 0);
	expect_content("/lib/probe.so in the new root", "/lib/probe.so", "libprobe-data");
	expect("/etc/probe is outside -> ENOENT", gopen("/etc/probe", O_RDONLY), TAWC_ENOENT);
	expect("bind outside the new root dropped -> ENOENT",
	       gopen("/lib64/probe.txt", O_RDONLY), TAWC_ENOENT);
	expect_content("bind inside re-anchored", "/test-bind/probe.txt", "from-bind-src");
	expect("chdir(/) -> 0", G(TAWC_SYS_chdir, "/"), 0);
	char cwd[64];
	long rv = G(TAWC_SYS_getcwd, cwd, sizeof cwd);
	check("getcwd -> \"/\"", rv == 2 && tawc_streq(cwd, "/"));

	expect("chroot(/sublink) follows the link -> 0", G(TAWC_SYS_chroot, "/sublink"), 0);
	expect_content("/probe.so at the link target", "/probe.so", "libprobe-data");
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
	{ "identity", case_identity },
	{ "open",     case_open },
	{ "stat",     case_stat },
	{ "cwd",      case_cwd },
	{ "write",    case_write },
#if defined(__x86_64__)
	{ "legacy",   case_legacy },
#endif
	{ "ioctl",    case_ioctl },
	{ "fds",      case_fds },
	{ "shm",      case_shm },
	{ "seccomp",  case_seccomp },
	{ "sigsys",   case_sigsys },
	{ "threads",  case_threads },
	{ "proc",     case_proc },
	{ "chroot",   case_chroot },
};

/* ----- entry ------------------------------------------------------- */

/* One child per case: state never leaks between cases, and a crash
 * costs one case. A clean exit is 0 (all ok) or 1 (some FAIL). */
static int run_case(const char *name, void (*fn)(void))
{
	long pid = RAW(NR_clone, 17 /*SIGCHLD*/);
	if (pid == 0) {
		cur_case = name;
		fails = 0;
		fn();
		tawc_exit_group(fails ? 1 : 0);
	}
	int status = -1;
	if (pid > 0) RAW(NR_wait4, pid, (long)&status, 0, 0);
	if (status == 0) return 0;
	if (pid < 0 || (status & 0x7f) || (status >> 8) != 1) {
		cur_case = name;
		step("case exits cleanly", 0, 1, pid < 0 ? pid : status);
	}
	return 1;
}

int tawcroot_rootfs_smoke_main(int argc, char **argv)
{
	static char src[TAWCROOT_MAX_BINDS][1024], dst[TAWCROOT_MAX_BINDS][1024];
	static const char *srcp[TAWCROOT_MAX_BINDS], *dstp[TAWCROOT_MAX_BINDS];
	static unsigned char ro[TAWCROOT_MAX_BINDS];
	static char store[1024];
	const char *rootfs = 0;
	size_t nb = 0;

	for (int i = 1; i + 1 < argc; i++) {
		if (tawc_streq(argv[i], "-r")) {
			rootfs = argv[++i];
		} else if (tawc_streq(argv[i], "-b") && nb < TAWCROOT_MAX_BINDS) {
			/* src:dst[:ro] */
			const char *s = argv[++i];
			size_t k = 0, j = 0;
			while (s[k] && s[k] != ':' && k + 1 < sizeof src[0]) {
				src[nb][k] = s[k];
				k++;
			}
			if (s[k] == ':') k++;
			while (s[k] && s[k] != ':' && j + 1 < sizeof dst[0])
				dst[nb][j++] = s[k++];
			ro[nb] = tawc_streq(s + k, ":ro");
			srcp[nb] = src[nb];
			dstp[nb] = dst[nb];
			nb++;
		}
	}
	if (!rootfs || rootfs[0] != '/') {
		check("-r ROOTFS is absolute", 0);
		return 1;
	}
	/* Production layout: the link store is <rootfs>/../tawcroot. */
	size_t pos = 0;
	tawc_str_append(store, sizeof store, &pos, rootfs);
	while (pos > 1 && store[pos - 1] == '/') pos--;
	while (pos > 1 && store[pos - 1] != '/') pos--;
	store[pos] = 0;
	tawc_str_append(store, sizeof store, &pos, "tawcroot");

	struct tawcroot_supervisor_args sa = {
		.rootfs_host_path = rootfs,
		.bind_src = srcp, .bind_dst = dstp, .bind_ro = ro, .n_binds = nb,
		.store_host_path = store,
	};
	tawcroot_supervisor_init(&sa);
	real_root = RAW(TAWC_SYS_geteuid) == 0;

	/* main.c prod_rootfs_init's tail: NNP, then the dispatch-derived
	 * filter. */
	check("PR_SET_NO_NEW_PRIVS", tawcroot_set_no_new_privs() == 0);
	int nrs[256];
	size_t n = tawcroot_dispatch_trap_list(nrs, sizeof nrs / sizeof nrs[0]);
	check("trap list fits", n <= sizeof nrs / sizeof nrs[0]);
	check("install seccomp filter",
	      n <= sizeof nrs / sizeof nrs[0] && tawcroot_install_filter(nrs, n) == 0);
	if (fails) return 1;

	int bad = 0;
	for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
		bad += run_case(cases[i].name, cases[i].fn);
	return bad ? 1 : 0;
}
