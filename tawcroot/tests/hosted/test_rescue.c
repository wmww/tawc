/* Hosted coverage for rescue.c's widen-and-retry rounds; the per-case
 * DAC rules are in test_dac_override.c. Skipped under real uid 0,
 * where the kernel never refuses. */

#include <cleat/test.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "hosted.h"
#include "../integration/rootfs_helpers.h"

#include "sysnr.h"

#define rescue_test(name) \
	static void test_##name([[maybe_unused]] TestCtx *test_ctx, \
				[[maybe_unused]] void const *_null_test_data)

static const char *hp(th_view *v, const char *guest)
{
	static char buf[4400];
	snprintf(buf, sizeof buf, "%s%s", v->root, guest);
	return buf;
}

/* The walk stops at the first unsearchable directory, so each one on
 * the way costs a round; parent-only syscalls never widen the leaf. */
rescue_test(rescue_two_nested_unsearchable_dirs)
{
	th_view v;
	th_setup(&v, "rescue-nested");

	test_true(rh_mkdir_p(hp(&v, "/run/a/b/c"), 0755));
	test_true(rh_write_text(hp(&v, "/run/a/b/f"), "deep\n"));
	test_int_eq(chmod(hp(&v, "/run/a/b"), 0600), 0);
	test_int_eq(chmod(hp(&v, "/run/a"), 0600), 0);

	struct stat st;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/run/a/b/f", &st,
			   AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, "/run/a/b/c/d",
			   0755, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/run/a/b/f",
			   0, 0, 0, 0), 0);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/run/a/b/c/new",
			 O_WRONLY | O_CREAT, 0600, 0, 0);
	test_true(fd >= 0);
	close((int)fd);

	chmod(hp(&v, "/run/a"), 0755);
	test_int_eq(lstat(hp(&v, "/run/a/b"), &st), 0);
	test_int_eq((long)(st.st_mode & 07777), 0600);
	chmod(hp(&v, "/run/a/b"), 0755);
	test_int_eq(lstat(hp(&v, "/run/a/b/c/d"), &st), 0);
	th_teardown(&v);
}

/* Slots are held only during a rescue: far more rescued calls than
 * slots, one after another, all succeed. */
rescue_test(rescue_slots_are_returned)
{
	th_view v;
	th_setup(&v, "rescue-slots");

	test_true(rh_mkdir_p(hp(&v, "/run/ro"), 0755));
	test_int_eq(chmod(hp(&v, "/run/ro"), 0555), 0);
	for (int i = 0; i < 100; i++) {
		char p[64];
		snprintf(p, sizeof p, "/run/ro/d%d", i);
		test_int_eq(th_sys(TAWC_SYS_mkdirat, AT_FDCWD, p, 0755,
				   0, 0, 0), 0);
	}
	chmod(hp(&v, "/run/ro"), 0755);
	th_teardown(&v);
}

/* inotify_add_watch needs read permission on the watched inode. */
rescue_test(rescue_inotify_watch_unreadable_file)
{
	th_view v;
	th_setup(&v, "rescue-inotify");
	test_true(rh_write_text(hp(&v, "/run/f"), "x\n"));
	test_int_eq(chmod(hp(&v, "/run/f"), 0), 0);
	int in = inotify_init1(IN_CLOEXEC);
	test_true(in >= 0);
	test_true(th_sys(TAWC_SYS_inotify_add_watch, in, "/run/f", IN_MODIFY,
			 0, 0, 0) >= 0);
	close(in);
	struct stat st;
	test_int_eq(stat(hp(&v, "/run/f"), &st), 0);
	test_int_eq((long)(st.st_mode & 07777), 0);
	th_teardown(&v);
}

/* A device node in an unwritable app-owned dir: the placeholder's
 * EACCES must reach the rescue, not be swallowed into a fake success
 * with nothing created. */
rescue_test(rescue_mknod_placeholder_unwritable_dir)
{
	th_view v;
	th_setup(&v, "rescue-mknod");
	test_true(rh_mkdir_p(hp(&v, "/run/ro"), 0755));
	test_int_eq(chmod(hp(&v, "/run/ro"), 0555), 0);
	test_int_eq(th_sys(TAWC_SYS_mknodat, AT_FDCWD, "/run/ro/null",
			   S_IFCHR | 0666, makedev(1, 3), 0, 0), 0);
	struct stat st;
	test_int_eq(lstat(hp(&v, "/run/ro/null"), &st), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq(stat(hp(&v, "/run/ro"), &st), 0);
	test_int_eq((long)(st.st_mode & 07777), 0555);
	chmod(hp(&v, "/run/ro"), 0755);
	th_teardown(&v);
}

/* `depth` nested 0600 directories over /run/n/f, then fstatat of f:
 * each directory costs one widen round, and there are four. Whatever
 * the outcome, every mode is back afterwards. */
static long nested_fstatat(TestCtx *test_ctx, th_view *v, int depth)
{
	char dirs[8][256];
	snprintf(dirs[0], sizeof dirs[0], "/run/n/d0");
	for (int i = 1; i < depth; i++)
		snprintf(dirs[i], sizeof dirs[i], "%s/d%d", dirs[i - 1], i);
	char f[300];
	snprintf(f, sizeof f, "%s/f", dirs[depth - 1]);
	test_true(rh_mkdir_p(hp(v, dirs[depth - 1]), 0755));
	test_true(rh_write_text(hp(v, f), "x\n"));
	for (int i = depth - 1; i >= 0; i--)
		test_int_eq(chmod(hp(v, dirs[i]), 0600), 0);

	struct stat st;
	long r = th_sys(TAWC_SYS_fstatat, AT_FDCWD, f, &st,
			AT_SYMLINK_NOFOLLOW, 0, 0);

	/* Outside in: each directory still 0600, then opened to look in
	 * the next one. */
	for (int i = 0; i < depth; i++) {
		test_int_eq(lstat(hp(v, dirs[i]), &st), 0);
		test_int_eq((long)(st.st_mode & 07777), 0600);
		chmod(hp(v, dirs[i]), 0755);
	}
	return r;
}

rescue_test(rescue_four_rounds_restore_modes)
{
	th_view v;
	th_setup(&v, "rescue-four");
	test_int_eq(nested_fstatat(test_ctx, &v, 4), 0);
	th_teardown(&v);
}

/* Round four still leaves it EACCES: nothing stays widened. */
rescue_test(rescue_failed_after_last_round_restores_modes)
{
	th_view v;
	th_setup(&v, "rescue-five");
	test_int_eq(nested_fstatat(test_ctx, &v, 5), -EACCES);
	th_teardown(&v);
}

register_dynamic_tests
{
	if (geteuid() == 0) return;
	csview mod = test_module_from_file(__FILE__);
#define REG(n) register_test(mod, c_sv(#n), test_##n, nullptr, nullptr)
	REG(rescue_two_nested_unsearchable_dirs);
	REG(rescue_slots_are_returned);
	REG(rescue_inotify_watch_unreadable_file);
	REG(rescue_mknod_placeholder_unwritable_dir);
	REG(rescue_four_rounds_restore_modes);
	REG(rescue_failed_after_last_round_restores_modes);
#undef REG
}
