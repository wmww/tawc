/* Handler-layer rootfs smoke: build a fake rootfs, run
 * `tawcroot-testhost -r <rootfs> -b ...` (tests/testhost/src/rootfs_smoke.c)
 * once per filter stack below, and register one cleat test per step.
 *
 * Variants (module names):
 *   rootfs_syscalls_smoke   tawcroot's filter alone: its own raw calls see
 *                           every modern syscall (native openat2,
 *                           faccessat2, close_range, statx, TCGETS2 paths).
 *   androidfilter           under androidfilter/wrap.c's untrusted_app
 *                           shape: openat2/faccessat2/clone3/close_range
 *                           RET_TRAP, x86_64 legacy NRs RET_TRAP, termios2
 *                           ioctls EACCES. The wrapper has no SIGSYS
 *                           handler, so any trapped syscall tawcroot issues
 *                           itself (or before its handler is up) kills the
 *                           run.
 *   androidfilter_nostatx   the same plus statx ENOSYS (pre-4.11 kernel,
 *                           wmww/tawc#30): every stat rides the fallback.
 *
 * Fixture (per variant, under TAWCROOT_TEST_TMPDIR/smoke-<module>/, the
 * production distros/<id>/{rootfs,tawcroot} layout):
 *   rootfs/etc/probe          "hello-from-rootfs\n"
 *   rootfs/etc/host-secret -> /etc/passwd
 *   rootfs/usr/lib/probe.so   "libprobe-data\n"
 *   rootfs/lib -> usr/lib, rootfs/usr/sublink -> lib, rootfs/run/
 *   bindsrc/probe.txt         "from-bind-src\n", bound at /lib64 and
 *                             /usr/test-bind; host /dev bound at /dev
 */

#include <cleat/test.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "steps.h"
#include "../integration/rootfs_helpers.h"

#ifndef TAWCROOT_ANDROID_FILTER_WRAP
# error "TAWCROOT_ANDROID_FILTER_WRAP must be passed via -D from tawcroot/Makefile"
#endif

#if defined(__x86_64__)
# define LEGACY "--include-legacy-x86_64",
#else
# define LEGACY
#endif
#define WRAP TAWCROOT_ANDROID_FILTER_WRAP, LEGACY "--xperm-tcgets2"

static const struct {
	const char *module;
	const char *wrap[6];
} variants[] = {
	{ "rootfs_syscalls_smoke", { NULL } },
	{ "androidfilter",         { WRAP, "--", NULL } },
	{ "androidfilter_nostatx", { WRAP, "--no-statx", "--", NULL } },
};

static bool build_fixture(const char *dir)
{
	char p[3][4200];
	snprintf(p[0], sizeof p[0], "%s/rootfs", dir);
	snprintf(p[1], sizeof p[1], "%s/bindsrc", dir);
	static const char *const dirs[] = { "etc", "usr/lib", "run" };
	for (size_t i = 0; i < 3; i++) {
		snprintf(p[2], sizeof p[2], "%s/%s", p[0], dirs[i]);
		if (!rh_mkdir_p(p[2], 0755)) return false;
	}
	if (!rh_mkdir_p(p[1], 0755)) return false;
	static const char *const files[][2] = {
		{ "rootfs/etc/probe",        "hello-from-rootfs\n" },
		{ "rootfs/usr/lib/probe.so", "libprobe-data\n" },
		{ "bindsrc/probe.txt",       "from-bind-src\n" },
	};
	for (size_t i = 0; i < 3; i++) {
		snprintf(p[2], sizeof p[2], "%s/%s", dir, files[i][0]);
		if (!rh_write_text(p[2], files[i][1])) return false;
	}
	static const char *const links[][2] = {
		{ "/etc/passwd", "rootfs/etc/host-secret" },
		{ "usr/lib",     "rootfs/lib" },
		{ "lib",         "rootfs/usr/sublink" },
	};
	for (size_t i = 0; i < 3; i++) {
		snprintf(p[2], sizeof p[2], "%s/%s", dir, links[i][1]);
		if (symlink(links[i][0], p[2]) != 0) return false;
	}
	return true;
}

register_dynamic_tests
{
	for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); i++) {
		csview mod = csview_from(variants[i].module);
		char dir[4096], root[4200], b1[4300], b2[4300];
		snprintf(dir, sizeof dir, "%s/smoke-%s", TAWCROOT_TEST_TMPDIR,
			 variants[i].module);
		rh_rmrf(dir);
		if (!build_fixture(dir)) {
			register_test_problem(mod, c_sv("fixture_setup"),
				cstr_from_fmt("failed to build %s", dir));
			continue;
		}
		snprintf(root, sizeof root, "%s/rootfs", dir);
		snprintf(b1, sizeof b1, "%s/bindsrc:lib64", dir);
		snprintf(b2, sizeof b2, "%s/bindsrc:usr/test-bind", dir);
		const char *args[] = { "-r", root, "-b", b1, "-b", b2,
				       "-b", "/dev:dev", NULL };
		steps_register_from_testhost_prefixed(
			mod, variants[i].wrap[0] ? variants[i].wrap : NULL, args);
		rh_rmrf(dir);
	}
}
