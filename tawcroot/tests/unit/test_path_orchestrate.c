/* Pure path helpers: the lexical fold and chroot bind re-anchoring. */

#include <cleat/test.h>
#include <stddef.h>
#include <string.h>

#include "errno_neg.h"
#include "path.h"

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
