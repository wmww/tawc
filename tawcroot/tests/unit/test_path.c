/* Pure path-layer tests: the lexical fold, chroot bind re-anchoring,
 * host→guest reverse translation and the /proc/self/maps rewriter. The
 * last two read only the view globals, which these tests point at fake
 * host paths — no files are touched. */

#include <cleat/test.h>
#include <stddef.h>
#include <string.h>

#include "errno_neg.h"
#include "path.h"
#include "proc_shadow.h"

static void mk_bind(struct tawcroot_bind *b, int fd, const char *dst)
{
	memset(b, 0, sizeof *b);
	b->src_fd  = fd;
	b->active  = 1;
	size_t n = strlen(dst);
	b->dst_len = n;
	memcpy(b->dst, dst, n);
	b->dst[n]  = 0;
}

test(fold_table)
{
	static const struct { const char *in, *out; long err; } T[] = {
		{ "/foo/bar",              "foo/bar", 0 },
		{ "///foo//bar///baz",     "foo/bar/baz", 0 },
		{ "/foo/bar/",             "foo/bar", 0 },
		{ "/./foo/./bar/.",        "foo/bar", 0 },
		{ "/foo/../../etc",        "etc", 0 },
		{ "/..",                   "", 0 },
		{ "/.",                    "", 0 },
		{ "/../../../../../../../../../../../../foo", "foo", 0 },
		{ "relative",              0, TAWC_ENOENT },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		char out[256];
		test_int_eq(tawcroot_path_fold_absolute(T[i].in, out, sizeof out),
			    T[i].err);
		if (!T[i].err) test_str_eq(out, T[i].out);
	}
	char small[8];
	test_int_eq(tawcroot_path_fold_absolute("/aaaaaaaaa/b", small,
						sizeof small), TAWC_ENAMETOOLONG);
}

/* Only leading `..` pop the (canonical) directory. */
test(join_table)
{
	static const struct { const char *dir, *rel, *out; } T[] = {
		{ "/a/b",  "c",            "/a/b/c" },
		{ "/a/b",  "..",           "/a/." },
		{ "/a/b",  "../",          "/a/." },
		{ "/a/b",  ".",            "/a/b/." },
		{ "/a/b",  ".//.././../c", "/c" },
		{ "/a/b",  "../../../..",  "/." },
		{ "/a/b",  "c/../d",       "/a/b/c/../d" },
		{ "/a/b",  "..c",          "/a/b/..c" },
		{ "/",     "c",            "/c" },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		char buf[64];
		strcpy(buf, T[i].dir);
		test_int_eq(tawcroot_path_join(buf, sizeof buf, T[i].rel), 0);
		test_str_eq(buf, T[i].out);
	}
	char small[8] = "/aaaa";
	test_int_eq(tawcroot_path_join(small, sizeof small, "bbbb"),
		    TAWC_ENAMETOOLONG);
}

/* ----- chroot bind re-anchoring (tawcroot_path_binds_reanchor) ----- */

test(reanchor_table)
{
	/* Each row re-anchors a fresh table of up to four binds; `want`
	 * is the resulting dst, or NULL for deactivated. */
	static const struct {
		const char *root;
		const char *dst[4];
		const char *want[4];
	} T[] = {
		/* chroot("/") (pacman 6.x): unchanged. */
		{ "/", { "dev/shm", "usr/lib" }, { "dev/shm", "usr/lib" } },
		/* Under the new root: keep the tail. Sibling, the root
		 * itself, and a prefix-sharing non-child: drop. */
		{ "/usr", { "usr/lib", "dev/shm", "usr", "usrlocal" },
		  { "lib", 0, 0, 0 } },
		/* Chroot INTO a bind dst: nested binds survive. */
		{ "/srv/b", { "srv/b", "srv/b/inner", "srv/b/inner/deep", "srv" },
		  { 0, "inner", "inner/deep", 0 } },
		/* Chroot below a bind dst: that bind is above the root. */
		{ "/srv/b/sub", { "srv/b", "srv/b/sub/x" }, { 0, "x" } },
		/* Trailing-slash-free guest form, repeated slashes tolerated. */
		{ "//usr", { "usr/lib" }, { "lib" } },
		/* No guest name for the new root: drop everything. */
		{ 0, { "usr/lib", "dev" }, { 0, 0 } },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		struct tawcroot_bind binds[4];
		size_t n = 0;
		for (; n < 4 && T[i].dst[n]; n++)
			mk_bind(&binds[n], 200 + (int)n, T[i].dst[n]);
		tawcroot_path_binds_reanchor(binds, n, T[i].root);
		for (size_t k = 0; k < n; k++) {
			if (!T[i].want[k]) {
				test_int_eq(binds[k].active, 0);
				test_int_eq((long)binds[k].dst_len, 0);
				continue;
			}
			test_int_eq(binds[k].active, 1);
			test_str_eq(binds[k].dst, T[i].want[k]);
			test_int_eq((long)binds[k].dst_len,
				    (long)strlen(T[i].want[k]));
		}
	}
}

test(reanchor_leaves_inactive_and_ro_alone)
{
	struct tawcroot_bind binds[2];
	mk_bind(&binds[0], 200, "usr/lib");
	binds[0].active = 0;
	mk_bind(&binds[1], 201, "usr/ro");
	binds[1].read_only = 1;
	tawcroot_path_binds_reanchor(binds, 2, "/usr");
	test_int_eq(binds[0].active, 0);
	test_str_eq(binds[0].dst, "usr/lib");
	test_int_eq(binds[1].active, 1);
	test_str_eq(binds[1].dst, "ro");
	test_int_eq(binds[1].read_only, 1);
}

struct fake_bind {
	const char *src, *dst;
	int ro;
};

static void view_reset(int *unused)
{
	(void)unused;
	memset(tawcroot_binds, 0, sizeof tawcroot_binds);
	tawcroot_n_binds = 0;
	tawcroot_rootfs_host_path[0] = 0;
	tawcroot_rootfs_host_path_len = 0;
	tawcroot_root_ro = 0;
}

static int fake_view(const char *root, int root_ro,
		     const struct fake_bind *binds)
{
	view_reset(0);
	strcpy(tawcroot_rootfs_host_path, root);
	tawcroot_rootfs_host_path_len = strlen(root);
	tawcroot_root_ro = root_ro;
	for (; binds && binds->src; binds++) {
		struct tawcroot_bind *b = &tawcroot_binds[tawcroot_n_binds++];
		strcpy(b->src, binds->src);
		strcpy(b->dst, binds->dst);
		b->src_len   = strlen(binds->src);
		b->dst_len   = strlen(binds->dst);
		b->read_only = binds->ro;
		b->active    = 1;
	}
	return 0;
}

/* The view lives until the end of the enclosing scope; the cleanup
 * resets it even when an assertion bails out early, so a failure can't
 * leak into the hosted tests (they assert a clean view at setup). */
#define FAKE_VIEW(root, ro, binds) \
	__attribute__((cleanup(view_reset))) int view_guard_ = \
		fake_view((root), (ro), (binds)); \
	(void)view_guard_

static const struct fake_bind B_SYSTEM[]  = { { "/system_real", "system", 0 }, { 0 } };
static const struct fake_bind B_NESTED[]  = { { "/host/a", "alpha", 0 }, { "/host/a/b", "beta", 0 }, { 0 } };
static const struct fake_bind B_INSIDE[]  = { { "/data/rootfs/lib", "lib-bound", 0 }, { 0 } };
static const struct fake_bind B_HOSTROOT[] = { { "/", "host", 0 }, { 0 } };
static const struct fake_bind B_ANCESTOR[] = { { "/data", "hostdata", 0 }, { 0 } };
static const struct fake_bind B_RO[] = {
	{ "/ro", "ro", 1 }, { "/ro/rw", "ro/rw", 0 }, { 0 },
};

test(reverse_translate_table)
{
	static const struct {
		const char *root;
		const struct fake_bind *binds;
		const char *host;
		const char *want;   /* NULL: -ENOENT */
	} T[] = {
		{ "/data/rootfs", 0, "/data/rootfs/usr/lib/libfoo.so", "/usr/lib/libfoo.so" },
		{ "/data/rootfs", 0, "/data/rootfs",       "/" },
		{ "/data/rootfs", 0, "/data/rootfs/",      "/" },
		{ "/data/rootfs", 0, "/data/rootfs-evil/foo", 0 },
		{ "/data/rootfs", 0, "/usr/lib/libtawcroot.so", 0 },
		/* `-r /`: the "/" prefix covers every absolute path. */
		{ "/", 0, "/tmp/x", "/tmp/x" },
		{ "/", 0, "/",      "/" },
		{ "/data/rootfs", B_SYSTEM, "/system_real/lib/libc.so", "/system/lib/libc.so" },
		{ "/data/rootfs", B_SYSTEM, "/system_real",             "/system" },
		{ "/data/rootfs", B_SYSTEM, "/system_real_x/foo",       0 },
		{ "/data/rootfs", B_NESTED, "/host/a/b/c", "/beta/c" },
		{ "/data/rootfs", B_NESTED, "/host/a/c",   "/alpha/c" },
		{ "/data/rootfs", B_INSIDE, "/data/rootfs/lib/libc.so", "/lib-bound/libc.so" },
		/* A bind of host "/" keeps the separator after its dst. */
		{ "/data/rootfs", B_HOSTROOT, "/etc/passwd", "/host/etc/passwd" },
		{ "/data/rootfs", B_HOSTROOT, "/",           "/host" },
		/* A bind src that is an ancestor of the rootfs loses to the
		 * longer rootfs prefix, as in forward translation. */
		{ "/data/rootfs", B_HOSTROOT, "/data/rootfs/usr/lib/libc.so", "/usr/lib/libc.so" },
		{ "/data/rootfs", B_ANCESTOR, "/data/rootfs/etc",  "/etc" },
		{ "/data/rootfs", B_ANCESTOR, "/data/other",       "/hostdata/other" },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		FAKE_VIEW(T[i].root, 0, T[i].binds);
		char out[64];
		long n = tawcroot_host_path_to_guest_abs(
			T[i].host, strlen(T[i].host), out, sizeof out);
		if (!T[i].want) {
			test_int_eq(n, -2);
			continue;
		}
		test_str_eq(out, T[i].want);
		test_int_eq(n, (long)strlen(T[i].want));
	}
}

test(reverse_translate_overflow_is_enametoolong)
{
	FAKE_VIEW("/data/rootfs", 0, 0);
	const char in[] = "/data/rootfs/usr/lib/libfoo.so";
	char small[8];
	test_int_eq(tawcroot_host_path_to_guest_abs(in, strlen(in), small,
						    sizeof small), -36);
	/* Exact fit: "/usr" + NUL. */
	char fit[5];
	test_int_eq(tawcroot_host_path_to_guest_abs("/data/rootfs/usr", 16,
						    fit, sizeof fit), 4);
	test_str_eq(fit, "/usr");
}

test(host_path_in_ro_bind_longest_prefix)
{
	FAKE_VIEW("/data/rootfs", 0, B_RO);
	test_true(tawcroot_host_path_in_ro_bind("/ro/x", 5));
	test_false(tawcroot_host_path_in_ro_bind("/ro/rw/x", 8));
	test_false(tawcroot_host_path_in_ro_bind("/data/rootfs/x", 14));
	test_false(tawcroot_host_path_in_ro_bind("/elsewhere", 10));
	tawcroot_root_ro = 1;
	test_true(tawcroot_host_path_in_ro_bind("/data/rootfs/x", 14));
	test_false(tawcroot_host_path_in_ro_bind("/ro/rw", 6));
}

test(host_path_under_boundaries)
{
	test_true(tawcroot_host_path_under("/a/b", 4, "/a", 2));
	test_true(tawcroot_host_path_under("/a", 2, "/a", 2));
	test_false(tawcroot_host_path_under("/ab", 3, "/a", 2));
	test_false(tawcroot_host_path_under("/", 1, "/a", 2));
	test_true(tawcroot_host_path_under("/tmp", 4, "/", 1));
	test_true(tawcroot_host_path_under("/", 1, "/", 1));
	test_false(tawcroot_host_path_under("/tmp", 4, "", 0));
}

/* --- whole-file maps rewrite ------------------------------------- */

test(maps_rewrite_table)
{
	static const struct {
		const char *root;
		const struct fake_bind *binds;
		const char *in, *want;   /* want NULL: verbatim */
	} T[] = {
		{ "/data/rootfs", 0,
		  "7f1234567000-7f1234589000 r-xp 00000000 08:01 1234567 /data/rootfs/usr/lib/libfoo.so\n",
		  "7f1234567000-7f1234589000 r-xp 00000000 08:01 1234567 /usr/lib/libfoo.so\n" },
		{ "/data/rootfs", 0,
		  "7ffd00000000-7ffd00021000 rw-p 00000000 00:00 0 [stack]\n"
		  "7ffd00023000-7ffd00024000 r-xp 00000000 00:00 0 [vdso]\n", 0 },
		/* Anonymous mapping: empty path field. */
		{ "/data/rootfs", 0, "7f0000000000-7f0000010000 rw-p 00000000 00:00 0 \n", 0 },
		{ "/data/rootfs", 0,
		  "7f1234567000-7f1234589000 r--p 00000000 08:01 999 /data/rootfs/tmp/scratch (deleted)\n",
		  "7f1234567000-7f1234589000 r--p 00000000 08:01 999 /tmp/scratch (deleted)\n" },
		/* " (" inside the host prefix is not the tag. */
		{ "/data/app (1)/rootfs", 0,
		  "a000-b000 r-xp 00000000 08:01 1 /data/app (1)/rootfs/usr/lib/libfoo.so\n"
		  "c000-d000 r--p 00000000 08:01 2 /data/app (1)/rootfs/tmp/scratch (deleted)\n",
		  "a000-b000 r-xp 00000000 08:01 1 /usr/lib/libfoo.so\n"
		  "c000-d000 r--p 00000000 08:01 2 /tmp/scratch (deleted)\n" },
		{ "/data/rootfs", 0,
		  "a000-b000 r--p 00000000 08:01 3 /data/rootfs/x (y)/z (deleted)\n",
		  "a000-b000 r--p 00000000 08:01 3 /x (y)/z (deleted)\n" },
		/* Outside the view: verbatim, line kept. */
		{ "/data/rootfs", 0,
		  "7f0000000000-7f0000020000 r-xp 00000000 08:01 1 /usr/lib/libtawcroot.so\n", 0 },
		{ "/data/rootfs", B_SYSTEM,
		  "a000-b000 r-xp 00000000 00:00 1 /data/rootfs/usr/lib/libc.so\n"
		  "c000-d000 r--p 00000000 00:00 0 [heap]\n"
		  "e000-f000 r-xp 00000000 00:00 2 /system_real/lib/libdl.so\n",
		  "a000-b000 r-xp 00000000 00:00 1 /usr/lib/libc.so\n"
		  "c000-d000 r--p 00000000 00:00 0 [heap]\n"
		  "e000-f000 r-xp 00000000 00:00 2 /system/lib/libdl.so\n" },
		/* Final line without '\n'. */
		{ "/data/rootfs", 0,
		  "a000-b000 r--p 00000000 00:00 0 [heap]\n"
		  "c000-d000 r-xp 00000000 00:00 1 /data/rootfs/usr/bin/sh",
		  "a000-b000 r--p 00000000 00:00 0 [heap]\n"
		  "c000-d000 r-xp 00000000 00:00 1 /usr/bin/sh" },
		/* Same precedence as an fd readlink of the same file. */
		{ "/data/rootfs", B_ANCESTOR,
		  "a000-b000 r-xp 00000000 00:00 1 /data/rootfs/usr/lib/libc.so.6\n",
		  "a000-b000 r-xp 00000000 00:00 1 /usr/lib/libc.so.6\n" },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		FAKE_VIEW(T[i].root, 0, T[i].binds);
		const char *want = T[i].want ? T[i].want : T[i].in;
		char out[512];
		long n = tawcroot_proc_maps_rewrite(T[i].in, strlen(T[i].in),
						    out, sizeof out);
		test_int_eq(n, (long)strlen(want));
		out[n] = 0;
		test_str_eq(out, want);
	}
}

test(maps_output_too_small_returns_nospc)
{
	FAKE_VIEW("/data/rootfs", 0, 0);
	const char in[] =
		"7f1234567000-7f1234589000 r-xp 00000000 08:01 1234567 /data/rootfs/usr/lib/libfoo.so\n";
	char small[16];
	test_int_eq(tawcroot_proc_maps_rewrite(in, strlen(in), small,
					       sizeof small), -28);
}
