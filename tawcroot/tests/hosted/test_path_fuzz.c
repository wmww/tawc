/* Random paths over random symlink trees. The path walk must agree with
 * the kernel's own resolver (openat2 RESOLVE_IN_ROOT, which is a chroot
 * without the privileges), and with binds and /proc in the view, where
 * there is no such reference, no path may leave it. Seeds are fixed, so
 * a failure reproduces. */

#include <cleat/test.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "hosted.h"
#include "../integration/rootfs_helpers.h"

#include "path.h"
#include "path_walk.h"

static uint64_t g_rng;

static unsigned rnd(unsigned n)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (unsigned)(g_rng >> 20) % n;
}

#define N_OF(a) (sizeof (a) / sizeof (a)[0])

static void random_path(char *out, size_t cap, const char *const *names,
			size_t n_names, int max, int absolute)
{
	size_t n = 0;
	if (absolute) out[n++] = '/';
	out[n] = 0;
	int k = 1 + (int)rnd((unsigned)max);
	for (int i = 0; i < k; i++) {
		const char *name = names[rnd((unsigned)n_names)];
		n += (size_t)snprintf(out + n, cap - n, "%s%s", name,
				      i < k - 1 || rnd(8) == 0 ? "/" : "");
	}
}

static const char *const g_dirs[] = {
	"a", "a/b", "a/b/c", "b", "b/a", "c", "c/a", "c/a/b",
};

/* Directories, a file in each and random links between them. */
static void random_tree(TestCtx *test_ctx, const char *root)
{
	static const char *const names[] = {
		"..", "..", "..", "a", "b", "c", "f", "l0", "l1", "l2", "l3",
		"lib", "usr", "mnt", ".", "", "missing",
	};
	char p[4400], target[256];
	for (size_t d = 0; d < N_OF(g_dirs); d++) {
		snprintf(p, sizeof p, "%s/%s", root, g_dirs[d]);
		test_true(rh_mkdir_p(p, 0755));
		snprintf(p, sizeof p, "%s/%s/f", root, g_dirs[d]);
		test_true(rh_write_text(p, "x"));
		for (int i = 0; i < 4; i++) {
			random_path(target, sizeof target, names, N_OF(names), 5,
				    rnd(3) == 0);
			if (!target[0]) strcpy(target, ".");
			snprintf(p, sizeof p, "%s/%s/l%d", root, g_dirs[d], i);
			test_int_eq(symlink(target, p), 0);
		}
	}
}

/* O_PATH open of a translated route, as the handlers issue it. */
static int open_route(const tawcroot_path_result *r, const char *suffix,
		      int flags)
{
	return openat(r->base_fd, suffix[0] ? suffix : ".",
		      O_PATH | O_CLOEXEC | flags);
}

/* An fd, or -errno. */
static int kernel_open(int root_fd, const char *path, int flags)
{
	struct open_how how = {
		.flags   = (unsigned)(O_PATH | O_CLOEXEC | flags),
		.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS,
	};
	long fd;
	/* EAGAIN: a rename somewhere on the system raced a `..`. */
	do fd = syscall(SYS_openat2, root_fd, path, &how, sizeof how);
	while (fd < 0 && errno == EAGAIN);
	return fd < 0 ? -errno : (int)fd;
}

test(path_walk_matches_kernel_resolver)
{
#if defined(__ANDROID__)
	printf("    skipping (openat2: not on every Android kernel)\n");
	return;
#else
	static const char *const names[] = {
		"..", "..", "..", "..", "a", "b", "c", "a", "b", "f", "l0",
		"l1", "l2", "l3", "lib", "usr", "missing", ".", "",
	};
	enum { TREES = 12, PATHS = 3000 };
	int compared = 0, opened = 0;
	for (int t = 0; t < TREES; t++) {
		g_rng = 0x9e3779b97f4a7c15ull * (uint64_t)(t + 1);
		th_view v;
		th_setup(&v, "fuzz-kernel");
		random_tree(test_ctx, v.root);
		int root_fd = open(v.root, O_PATH | O_DIRECTORY | O_CLOEXEC);
		test_true(root_fd >= 0);
		int probe = kernel_open(root_fd, "/", 0);
		if (probe < 0) {
			printf("    skipping (no openat2: %d)\n", probe);
			test_int_eq(close(root_fd), 0);
			th_teardown(&v);
			return;
		}
		test_int_eq(close(probe), 0);

		int bad = 0;
		for (int i = 0; i < PATHS && bad < 5; i++) {
			char path[256], suffix[4096];
			random_path(path, sizeof path, names, N_OF(names), 9, 1);
			int nofollow = rnd(2) ? O_NOFOLLOW : 0;

			int want = kernel_open(root_fd, path, nofollow);
			tawcroot_path_result r = tawcroot_path_translate(
				path, suffix, sizeof suffix,
				nofollow ? TAWCROOT_PATH_NOFOLLOW
					 : TAWCROOT_PATH_FOLLOW,
				TAWCROOT_PATH_INTENT_READ);
			int got = (int)r.err;
			if (!r.err) {
				got = open_route(&r, suffix, O_NOFOLLOW);
				if (got < 0) got = -errno;
			}
			struct stat ws, gs;
			int same = want < 0 || got < 0
				? want == got
				: fstat(want, &ws) == 0 && fstat(got, &gs) == 0 &&
				  ws.st_dev == gs.st_dev && ws.st_ino == gs.st_ino;
			if (!same) {
				printf("    tree %d %s%s: kernel %d, got %d "
				       "via \"%s\"\n", t, path,
				       nofollow ? " (nofollow)" : "", want, got,
				       r.err ? "" : suffix);
				bad++;
			}
			opened += want >= 0;
			compared++;
			if (want >= 0) close(want);
			if (got >= 0) close(got);
		}
		test_int_eq(bad, 0);
		test_int_eq(close(root_fd), 0);
		th_teardown(&v);
	}
	/* The comparison is worth something only if both outcomes occur. */
	test_true(opened > compared / 10 && opened < compared * 9 / 10);
#endif
}

static int under(const char *host, const char *prefix)
{
	return tawcroot_host_path_under(host, strlen(host), prefix,
					strlen(prefix));
}

test(path_walk_stays_in_view)
{
	enum { TREES = 8, PATHS = 3000 };
	int opened = 0;
	for (int t = 0; t < TREES; t++) {
		g_rng = 0xd1342543de82ef95ull * (uint64_t)(t + 1);
		th_view v;
		th_setup(&v, "fuzz-view");
		random_tree(test_ctx, v.root);
		th_add_bind(&v, "/mnt");            /* 0 */
		th_add_bind_ro(&v, "/mnt/a/ro");    /* 1 */
		test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
		/* Links inside a bind name host paths by design, so this one
		 * holds none that lead out. */
		char p[4400];
		snprintf(p, sizeof p, "%s/a/b", tawcroot_binds[0].src);
		test_true(rh_mkdir_p(p, 0755));
		snprintf(p, sizeof p, "%s/l0", tawcroot_binds[0].src);
		test_int_eq(symlink("a/b", p), 0);
		snprintf(p, sizeof p, "%s/a/l1", tawcroot_binds[0].src);
		test_int_eq(symlink("../a/./b/..", p), 0);
		snprintf(p, sizeof p, "%s/a", v.root);
		test_int_eq(chdir(p), 0);

		/* Reserved fds must not exist by any name. */
		char resv[16];
		snprintf(resv, sizeof resv, "fd/%d", tawcroot_rootfs_fd);
		const char *const names[] = {
			"..", "..", "..", "..", "a", "b", "c", "f", "l0", "l1",
			"l2", "l3", "lib", "mnt", "mnt", "mnt/a/ro", "ro",
			"proc/self", "self", "root", "cwd", "fd", "task", resv,
			"proc/self/root", "proc/self/cwd", "missing", ".", "",
		};
		int bad = 0;
		for (int i = 0; i < PATHS && bad < 5; i++) {
			char path[256], suffix[4096], host[4096];
			random_path(path, sizeof path, names, N_OF(names), 6,
				    rnd(3) != 0);
			if (!path[0]) continue;
			tawcroot_path_mode mode = (tawcroot_path_mode)rnd(4);
			int write = mode == TAWCROOT_PATH_PARENT_CREATE ||
				    mode == TAWCROOT_PATH_PARENT_REMOVE;
			tawcroot_path_result r = tawcroot_path_translate(
				path, suffix, sizeof suffix, mode,
				TAWCROOT_PATH_INTENT_READ);
			if (r.err) continue;
			/* The PARENT modes' syscalls never follow a leaf, open
			 * does behind a trailing '/'. */
			size_t sl = strlen(suffix);
			if (write && sl && suffix[sl - 1] == '/')
				suffix[sl - 1] = 0;
			const char *why = 0;
			host[0] = 0;
			if (tawcroot_path_find_dotdot(suffix) >= 0)
				why = "`..` left in the suffix";
			int fd = open_route(&r, suffix,
					    mode == TAWCROOT_PATH_FOLLOW
						    ? 0 : O_NOFOLLOW);
			if (!why && fd >= 0) {
				opened++;
				if (tawcroot_proc_fd_to_host_path(
					    fd, host, sizeof host) < 0)
					why = "no host path";
				else if (!under(host, v.root) &&
					 !under(host, tawcroot_binds[0].src) &&
					 !under(host, tawcroot_binds[1].src) &&
					 !under(host, "/proc"))
					why = "left the view";
				else if (write && under(host, tawcroot_binds[1].src))
					why = "write into the RO bind";
			}
			if (why) {
				printf("    tree %d mode %d %s: %s (\"%s\", %s)\n",
				       t, mode, path, why, suffix, host);
				bad++;
			}
			if (fd >= 0) close(fd);
		}
		test_int_eq(bad, 0);
		test_int_eq(chdir("/"), 0);
		th_teardown(&v);
	}
	if (opened <= TREES * PATHS / 10) printf("    only %d opened\n", opened);
	test_true(opened > TREES * PATHS / 10);
}
