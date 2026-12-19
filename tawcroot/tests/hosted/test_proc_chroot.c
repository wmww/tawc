/* Hosted handler-level tests for the /proc shadows (proc_shadow.c) and
 * chroot emulation (chroot.c). Both run their full production pipelines
 * in-process under ASan: the maps shadow's growable mmap read + rewrite
 * + memfd synthesis, and chroot's translate → reserve → bind-reanchor →
 * memo-rebuild sequence. See hosted.h. */

#include <cleat/test.h>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hosted.h"
#include "../integration/rootfs_helpers.h"

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "path.h"
#include "proc_shadow.h"
#include "syscalls_fs_internal.h"
#include "sysnr.h"

/* --- /proc shadows through the openat handler --------------------------- */

test(hosted_proc_self_maps_shadow_synthesized)
{
	th_view v;
	th_setup(&v, "proc-maps");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/maps",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);

	/* The shadow is a fully-materialized memfd: the whole rewritten
	 * maps content must be readable and look like a maps file. */
	char buf[8192];
	size_t total = 0;
	long n;
	while ((n = read((int)fd, buf, sizeof buf - 1)) > 0) {
		if (total == 0) {
			buf[n] = 0;
			/* First chunk: starts with a hex address range. */
			test_nonnull(strchr(buf, '-'));
			test_nonnull(strstr(buf, " r"));
		}
		total += (size_t)n;
	}
	test_int_eq(n, 0);
	test_true(total > 0);

	/* memfd, not the real procfs file: lseek back works and the size
	 * is stable (procfs maps reads are generated per-read). */
	test_int_eq(lseek((int)fd, 0, SEEK_SET), 0);

	test_int_eq(close((int)fd), 0);
	th_teardown(&v);
}

test(hosted_proc_thread_self_maps_shadow_synthesized)
{
	th_view v;
	th_setup(&v, "proc-tsmaps");

	/* /proc/thread-self/maps is per-mm — identical content class to
	 * /proc/self/maps — and must hit the same shadow. Untranslated,
	 * it leaks raw host paths the guest view doesn't contain. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/thread-self/maps",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);

	/* Discriminate shadow from a passed-through procfs open: the
	 * shadow is a fully-materialized memfd with a real size, while
	 * procfs maps files stat as size 0. */
	struct stat st;
	test_int_eq(fstat((int)fd, &st), 0);
	test_true(st.st_size > 0);

	char buf[512] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_nonnull(strchr(buf, '-'));

	test_int_eq(close((int)fd), 0);
	th_teardown(&v);
}

test(hosted_proc_overflowuid_shadow_content)
{
	th_view v;
	th_setup(&v, "proc-ovfl");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD,
			 "/proc/sys/kernel/overflowuid", O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[16] = {0};
	test_int_eq(read((int)fd, buf, sizeof buf - 1), 6);
	test_str_eq(buf, "65534\n");
	test_int_eq(close((int)fd), 0);

	long gfd = th_sys(TAWC_SYS_openat, AT_FDCWD,
			  "/proc/sys/kernel/overflowgid", O_RDONLY, 0, 0, 0);
	test_true(gfd >= 0);
	memset(buf, 0, sizeof buf);
	test_int_eq(read((int)gfd, buf, sizeof buf - 1), 6);
	test_str_eq(buf, "65534\n");
	test_int_eq(close((int)gfd), 0);

	/* fd-relative off a /proc dirfd reaches the shadow too; O_PATH
	 * never does. */
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	int pfd = open("/proc", O_PATH | O_DIRECTORY | O_CLOEXEC);
	test_true(pfd >= 0);
	for (int opath = 0; opath < 2; opath++) {
		long f = th_sys(TAWC_SYS_openat, pfd, "sys/kernel/overflowuid",
				opath ? O_PATH : O_RDONLY, 0, 0, 0);
		char lp[64], link[128] = {0};
		snprintf(lp, sizeof lp, "/proc/self/fd/%ld", f);
		bool shadow = f >= 0 && readlink(lp, link, sizeof link - 1) > 0 &&
			strncmp(link, "/memfd:tawcroot-overflowuid", 27) == 0;
		test_int_eq(shadow, !opath);
		if (f >= 0) test_int_eq(close((int)f), 0);
	}
	test_int_eq(close(pfd), 0);

	th_teardown(&v);
}

/* --- shadow metadata: stat / statx / access ----------------------------- */

/* Every shadowed absolute path, with the kind it must classify to. The
 * lockstep test below asserts this covers every kind the classifier
 * knows, so adding a shadow to one surface only fails CI. */
static const struct { const char *path; int kind; } shadow_paths[] = {
	{ "/proc/self/maps",                 TAWCROOT_PROC_SHADOW_MAPS },
	{ "/proc/sys/kernel/overflowuid",    TAWCROOT_PROC_SHADOW_OVERFLOWUID },
	{ "/proc/sys/kernel/overflowgid",    TAWCROOT_PROC_SHADOW_OVERFLOWGID },
	{ "/proc/bus/pci/devices",           TAWCROOT_PROC_SHADOW_PCI_DEVICES },
	{ "/proc/stat",                      TAWCROOT_PROC_SHADOW_STAT },
	{ "/proc/version",                   TAWCROOT_PROC_SHADOW_VERSION },
	{ "/proc/uptime",                    TAWCROOT_PROC_SHADOW_UPTIME },
	{ "/proc/loadavg",                   TAWCROOT_PROC_SHADOW_LOADAVG },
	{ "/proc/sysvipc/msg",               TAWCROOT_PROC_SHADOW_SYSVIPC_MSG },
	{ "/proc/sysvipc/sem",               TAWCROOT_PROC_SHADOW_SYSVIPC_SEM },
	{ "/proc/sysvipc/shm",               TAWCROOT_PROC_SHADOW_SYSVIPC_SHM },
	{ "/proc/sys/kernel/msgmax",         TAWCROOT_PROC_SHADOW_MSGMAX },
	{ "/proc/sys/kernel/msgmnb",         TAWCROOT_PROC_SHADOW_MSGMNB },
	{ "/proc/sys/kernel/msgmni",         TAWCROOT_PROC_SHADOW_MSGMNI },
	{ "/proc/sys/kernel/sem",            TAWCROOT_PROC_SHADOW_SEM },
	{ "/proc/sys/kernel/shmmax",         TAWCROOT_PROC_SHADOW_SHMMAX },
	{ "/proc/sys/kernel/shmall",         TAWCROOT_PROC_SHADOW_SHMALL },
	{ "/proc/sys/kernel/shmmni",         TAWCROOT_PROC_SHADOW_SHMMNI },
	{ "/proc/sys/kernel/hostname",       TAWCROOT_PROC_SHADOW_HOSTNAME },
};
#define N_SHADOW_PATHS ((int)(sizeof shadow_paths / sizeof shadow_paths[0]))

test(proc_shadow_classify_table)
{
	static const struct { const char *rel; int kind; } T[] = {
		{ "stat",                TAWCROOT_PROC_SHADOW_STAT },
		{ "self/maps",           TAWCROOT_PROC_SHADOW_MAPS },
		{ "thread-self/maps",    TAWCROOT_PROC_SHADOW_MAPS },
		{ "stat/",               TAWCROOT_PROC_SHADOW_NONE },
		{ "1/maps",              TAWCROOT_PROC_SHADOW_NONE },
		{ "self/status",         TAWCROOT_PROC_SHADOW_NONE },
		{ "bus/pci",             TAWCROOT_PROC_SHADOW_NONE },
		{ "bus/pci/devices-evil", TAWCROOT_PROC_SHADOW_NONE },
		{ "sys/kernel/overflowuid-evil", TAWCROOT_PROC_SHADOW_NONE },
		{ "",                    TAWCROOT_PROC_SHADOW_NONE },
		{ NULL,                  TAWCROOT_PROC_SHADOW_NONE },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++)
		test_int_eq(tawcroot_proc_shadow_classify(T[i].rel), T[i].kind);
}

/* Every way to name a shadowed file reaches the shadow (our version
 * string has no "(gcc"-style build host), and nothing else does: the
 * kind follows what the path resolves to, not how it reads. */
static int shadow_kind_at(TestCtx *test_ctx, int dirfd, const char *path)
{
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	struct fs_path t;
	test_int_eq(tawcroot_fs_translate_at(scratch, 0, dirfd, path,
					     TAWCROOT_PATH_FOLLOW,
					     TAWCROOT_PATH_INTENT_READ, &t), 0);
	return tawcroot_fs_proc_shadow(&t);
}

test(hosted_proc_shadow_every_spelling)
{
	th_view v;
	th_setup(&v, "proc-spell");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "/proc/version", AT_FDCWD,
			   "/etc/ver", 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "../proc", AT_FDCWD,
			   "/etc/p", 0, 0, 0), 0);
	long pfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(pfd >= 0);
	test_int_eq(th_sys(TAWC_SYS_chdir, "/proc/sys", 0, 0, 0, 0, 0), 0);

	const struct { int dirfd; const char *path; int kind; } T[] = {
		{ AT_FDCWD, "/proc/./stat",            TAWCROOT_PROC_SHADOW_STAT },
		{ AT_FDCWD, "/proc//self/maps",        TAWCROOT_PROC_SHADOW_MAPS },
		{ AT_FDCWD, "/proc/self/../self/maps", TAWCROOT_PROC_SHADOW_MAPS },
		{ AT_FDCWD, "/proc/../proc/version",   TAWCROOT_PROC_SHADOW_VERSION },
		{ AT_FDCWD, "//proc/version",          TAWCROOT_PROC_SHADOW_VERSION },
		{ AT_FDCWD, "../version",              TAWCROOT_PROC_SHADOW_VERSION },
		{ AT_FDCWD, "kernel/overflowuid",      TAWCROOT_PROC_SHADOW_OVERFLOWUID },
		{ AT_FDCWD, "/etc/ver",                TAWCROOT_PROC_SHADOW_VERSION },
		{ AT_FDCWD, "/etc/p/stat",             TAWCROOT_PROC_SHADOW_STAT },
		{ AT_FDCWD, "/proc/self/root/proc/stat", TAWCROOT_PROC_SHADOW_STAT },
		{ AT_FDCWD, "/proc/self/cwd/../stat",  TAWCROOT_PROC_SHADOW_STAT },
		{ (int)pfd, "version",                 TAWCROOT_PROC_SHADOW_VERSION },
		{ (int)pfd, "./self/maps",             TAWCROOT_PROC_SHADOW_MAPS },
		{ AT_FDCWD, "/proc/stat/",             TAWCROOT_PROC_SHADOW_NONE },
		{ AT_FDCWD, "/proc/stat/.",            TAWCROOT_PROC_SHADOW_NONE },
		{ AT_FDCWD, "/proc/../etc/stat",       TAWCROOT_PROC_SHADOW_NONE },
		{ AT_FDCWD, "version",                 TAWCROOT_PROC_SHADOW_NONE },
		{ AT_FDCWD, "/proc/self/cwd/../maps",  TAWCROOT_PROC_SHADOW_NONE },
		{ AT_FDCWD, "/procx/stat",             TAWCROOT_PROC_SHADOW_NONE },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		int k = shadow_kind_at(test_ctx, T[i].dirfd, T[i].path);
		if (k != T[i].kind) printf("    row %zu: %s\n", i, T[i].path);
		test_int_eq(k, T[i].kind);
	}
	/* readlink classifies the same way. */
	char buf[256] = {0};
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "../self/cwd", buf,
			   sizeof buf - 1, 0, 0), (long)strlen("/proc/sys"));
	test_str_eq(buf, "/proc/sys");
	test_int_eq(close((int)pfd), 0);
	test_int_eq(chdir("/"), 0);
	th_teardown(&v);
}

test(hosted_proc_shadow_metadata_synthesized)
{
	th_view v;
	th_setup(&v, "proc-meta");

	for (int i = 0; i < N_SHADOW_PATHS; i++) {
		const char *path = shadow_paths[i].path;
		test_int_eq(tawcroot_proc_shadow_classify(path + 6),
			    shadow_paths[i].kind);

		struct stat st;
		memset(&st, 0xff, sizeof st);
		test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, path,
				   &st, 0, 0, 0), 0);
		test_true(S_ISREG(st.st_mode));
		test_int_eq(st.st_uid, 0);
		test_int_eq(st.st_gid, 0);
		test_int_eq(st.st_nlink, 1);
		test_int_eq(st.st_size, 0);

		struct statx stx;
		memset(&stx, 0xff, sizeof stx);
		test_int_eq(th_sys(TAWC_SYS_statx, AT_FDCWD, path, 0,
				   STATX_BASIC_STATS, &stx, 0), 0);
		test_true(S_ISREG(stx.stx_mode));
		test_int_eq(stx.stx_uid, 0);
		test_int_eq(stx.stx_gid, 0);
		test_int_eq(stx.stx_nlink, 1);
		test_int_eq(stx.stx_size, 0);
		test_int_eq(stx.stx_mask & STATX_BASIC_STATS,
			    STATX_BASIC_STATS);

		/* 0444: readable and existing, never writable or
		 * executable. */
		test_int_eq(th_sys(TAWC_SYS_faccessat, AT_FDCWD, path,
				   F_OK, 0, 0, 0), 0);
		test_int_eq(th_sys(TAWC_SYS_faccessat, AT_FDCWD, path,
				   R_OK, 0, 0, 0), 0);
		test_int_eq(th_sys(TAWC_SYS_faccessat, AT_FDCWD, path,
				   W_OK, 0, 0, 0), TAWC_EACCES);
		test_int_eq(th_sys(TAWC_SYS_faccessat, AT_FDCWD, path,
				   X_OK, 0, 0, 0), TAWC_EACCES);
	}

	th_teardown(&v);
}

test(hosted_proc_shadow_metadata_fd_relative)
{
	th_view v;
	th_setup(&v, "proc-metarel");

	/* fstatat(<fd of /proc>, "version") must reach the shadow too —
	 * the composed form is what a guest that cached a /proc dirfd
	 * uses, and without the compose it hits the denied inode. */
	int pfd = open("/proc", O_PATH | O_DIRECTORY | O_CLOEXEC);
	test_true(pfd >= 0);

	struct stat st;
	memset(&st, 0xff, sizeof st);
	test_int_eq(th_sys(TAWC_SYS_fstatat, pfd, "version", &st, 0, 0, 0), 0);
	test_true(S_ISREG(st.st_mode));
	test_int_eq(st.st_size, 0);
	test_int_eq(st.st_uid, 0);

	struct statx stx;
	memset(&stx, 0xff, sizeof stx);
	test_int_eq(th_sys(TAWC_SYS_statx, pfd, "uptime", 0,
			   STATX_BASIC_STATS, &stx, 0), 0);
	test_true(S_ISREG(stx.stx_mode));
	test_int_eq(stx.stx_size, 0);

	test_int_eq(th_sys(TAWC_SYS_faccessat, pfd, "loadavg", R_OK,
			   0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_faccessat, pfd, "loadavg", W_OK,
			   0, 0, 0), TAWC_EACCES);

	/* The open surface takes the same composed path. */
	long fd = th_sys(TAWC_SYS_openat, pfd, "version", O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	test_int_eq(close(pfd), 0);
	th_teardown(&v);
}

test(hosted_proc_shadow_open_stat_lockstep)
{
	th_view v;
	th_setup(&v, "proc-lockstep");

	/* Cover check: shadow_paths must name every kind the classifier
	 * knows. A new kind added to proc_shadow.h without a table entry
	 * (hence without both surfaces exercised) fails here. */
	for (int kind = 1; kind <= TAWCROOT_PROC_SHADOW_KIND_MAX; kind++) {
		int found = 0;
		for (int i = 0; i < N_SHADOW_PATHS; i++)
			if (shadow_paths[i].kind == kind) found = 1;
		test_int_eq(found, 1);
	}

	/* Every kind that opens must also stat, and vice versa: a path
	 * that stats fine but fails to open is a worse lie than one that
	 * fails both ways. */
	for (int i = 0; i < N_SHADOW_PATHS; i++) {
		const char *path = shadow_paths[i].path;
		long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, path,
				 O_RDONLY, 0, 0, 0);
		test_true(fd >= 0);
		test_int_eq(close((int)fd), 0);

		struct stat st;
		test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, path,
				   &st, 0, 0, 0), 0);
	}

	th_teardown(&v);
}

/* --- new content synthesizers ------------------------------------------ */

/* Read a shadow through the openat handler into `buf` (NUL-terminated).
 * Returns the byte count. */
static long read_shadow(TestCtx *test_ctx, const char *path,
			char *buf, size_t cap)
{
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, path, O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	long n = read((int)fd, buf, cap - 1);
	test_true(n > 0);
	buf[n] = 0;
	test_int_eq(close((int)fd), 0);
	return n;
}

test(hosted_proc_version_shadow_content)
{
	th_view v;
	th_setup(&v, "proc-version");

	char buf[512];
	read_shadow(test_ctx, "/proc/version", buf, sizeof buf);

	/* Kernel shape, with our marker in the builder parenthetical —
	 * the host's real /proc/version IS readable, so the marker is
	 * what distinguishes the shadow from a passthrough. */
	test_true(strncmp(buf, "Linux version ", 14) == 0);
	test_nonnull(strstr(buf, "(tawcroot@android)"));
	test_int_eq(buf[strlen(buf) - 1], '\n');

	/* Un-canonical spelling: still the shadow. */
	read_shadow(test_ctx, "/proc/./version", buf, sizeof buf);
	test_nonnull(strstr(buf, "(tawcroot@android)"));

	th_teardown(&v);
}

test(hosted_proc_uptime_shadow_content)
{
	th_view v;
	th_setup(&v, "proc-uptime");

	char buf[128];
	read_shadow(test_ctx, "/proc/uptime", buf, sizeof buf);

	/* "<up>.<cs> <idle>.<cs>\n", both non-negative and EQUAL — the
	 * idle figure must agree with the all-idle cpu line /proc/stat
	 * emits or procps prints negative CPU usage. */
	char *end = NULL;
	double up = strtod(buf, &end);
	test_true(end != buf);
	test_true(up >= 0.0);
	char *end2 = NULL;
	double idle = strtod(end, &end2);
	test_true(end2 != end);
	test_true(idle >= 0.0);
	test_true(up == idle);
	test_str_eq(end2, "\n");

	th_teardown(&v);
}

test(hosted_proc_loadavg_shadow_content)
{
	th_view v;
	th_setup(&v, "proc-loadavg");

	char buf[128];
	read_shadow(test_ctx, "/proc/loadavg", buf, sizeof buf);

	char want[64];
	snprintf(want, sizeof want, "0.00 0.00 0.00 1/1 %d\n", getpid());
	test_str_eq(buf, want);

	th_teardown(&v);
}

test(hosted_proc_bus_pci_devices_shadow_empty)
{
	th_view v;
	th_setup(&v, "proc-pci");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/bus/pci/devices",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[8];
	test_int_eq(read((int)fd, buf, sizeof buf), 0);  /* empty file */
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

test(proc_link_classify_table)
{
	char own_exe[64], own_task_exe[64], own_cwd[64], own_fd[64];
	snprintf(own_exe, sizeof own_exe, "%d/exe", getpid());
	snprintf(own_task_exe, sizeof own_task_exe, "self/task/%d/exe",
		 getpid());
	snprintf(own_cwd, sizeof own_cwd, "%d/cwd", getpid());
	snprintf(own_fd, sizeof own_fd, "%d/fd/0", getpid());
	const struct { const char *path; int want; } T[] = {
		{ "self/exe",        TAWCROOT_PROC_LINK_EXE_SELF },
		{ "thread-self/exe", TAWCROOT_PROC_LINK_EXE_SELF },
		{ own_exe,                 TAWCROOT_PROC_LINK_EXE_SELF },
		{ own_task_exe,            TAWCROOT_PROC_LINK_EXE_SELF },
		/* Another process's exe must not be substituted. */
		{ "1/exe",           TAWCROOT_PROC_LINK_EXE_OTHER },
		{ "1/task/1/exe",    TAWCROOT_PROC_LINK_EXE_OTHER },
		{ "self/cwd",        TAWCROOT_PROC_LINK_CWD },
		{ own_cwd,                 TAWCROOT_PROC_LINK_CWD },
		{ "1/cwd",           TAWCROOT_PROC_LINK_NONE },
		/* fd links: any pid. */
		{ "self/fd/3",       TAWCROOT_PROC_LINK_FD },
		{ "1/fd/44",         TAWCROOT_PROC_LINK_FD },
		{ own_fd,                  TAWCROOT_PROC_LINK_FD },
		{ "self/exec",       TAWCROOT_PROC_LINK_NONE },
		{ "self",            TAWCROOT_PROC_LINK_NONE },
		{ "self/cwd2",       TAWCROOT_PROC_LINK_NONE },
		{ "self/root",       TAWCROOT_PROC_LINK_NONE },
		{ "self/maps",       TAWCROOT_PROC_LINK_NONE },
		{ "self/fd",         TAWCROOT_PROC_LINK_NONE },
		{ "self/fd/",        TAWCROOT_PROC_LINK_NONE },
		{ "self/fd/3x",      TAWCROOT_PROC_LINK_NONE },
		{ "self/fdinfo/3",   TAWCROOT_PROC_LINK_NONE },
		{ NULL,                    TAWCROOT_PROC_LINK_NONE },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		test_int_eq(tawcroot_proc_link_classify(T[i].path), T[i].want);
	}
}

test(hosted_readlink_proc_self_cwd_returns_guest_path)
{
	th_view v;
	th_setup(&v, "proc-rdcwd");

	char p[4200];
	snprintf(p, sizeof p, "%s/etc/sub", v.root);
	test_int_eq(chdir(p), 0);

	char buf[256] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/cwd",
			buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/etc/sub"));
	test_str_eq(buf, "/etc/sub");

	/* Numeric-pid form. */
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	char own[64];
	snprintf(own, sizeof own, "/proc/%d/cwd", getpid());
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, own,
		   buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/etc/sub"));
	test_str_eq(buf, "/etc/sub");

	/* Fd-relative form: readlinkat(<fd of /proc/self>, "cwd"). */
	int pfd = open("/proc/self", O_PATH | O_DIRECTORY | O_CLOEXEC);
	test_true(pfd >= 0);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, pfd, "cwd", buf, sizeof buf - 1,
		   0, 0);
	test_int_eq(n, (long)strlen("/etc/sub"));
	test_str_eq(buf, "/etc/sub");
	test_int_eq(close(pfd), 0);

	/* Truncation contract matches readlink(2): short buffer gets a
	 * partial, non-NUL-padded copy. */
	char tiny[6];
	memset(tiny, 'Z', sizeof tiny);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/cwd",
		   tiny, 4, 0, 0);
	test_int_eq(n, 4);
	test_true(memcmp(tiny, "/etc", 4) == 0);
	test_true(tiny[4] == 'Z');  /* untouched past bufsiz */

	/* Kernel cwd outside the view: refuse (like getcwd), don't leak
	 * the host path. */
	test_int_eq(chdir("/"), 0);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/cwd",
			   buf, sizeof buf - 1, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

/* /proc/<pid>/fd/<n> magic links resolve to HOST paths; in-view targets
 * must come back reverse-translated as guest paths. Bun's realpath
 * (Claude Code et al.) canonicalizes its cwd via open(dir) +
 * readlink(/proc/self/fd/<n>), then ENOENT'd on the leaked host path.
 * Outside-view targets ("pipe:[...]", app-private files) pass through
 * verbatim — fd links legitimately point outside the view. */
test(hosted_readlink_proc_fd_link_returns_guest_path)
{
	th_view v;
	th_setup(&v, "proc-rdfd");

	/* Route guest /proc to the host's (in production /proc is a
	 * bind) so the translated readlink reaches the real magic link. */
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	/* In-view directory fd: link reads back as the GUEST path. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/sub",
			 O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(fd >= 0);
	char link[64];
	snprintf(link, sizeof link, "/proc/self/fd/%ld", fd);
	char buf[256] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link,
			buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/etc/sub"));
	test_str_eq(buf, "/etc/sub");

	/* Numeric-pid form. */
	snprintf(link, sizeof link, "/proc/%d/fd/%ld", getpid(), fd);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link,
		   buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/etc/sub"));
	test_str_eq(buf, "/etc/sub");

	/* Fd-relative form, as `ls -l /proc/self/fd` issues it:
	 * readlinkat(<fd of /proc/self/fd>, "<n>"). */
	int pfd = open("/proc/self/fd", O_PATH | O_DIRECTORY | O_CLOEXEC);
	test_true(pfd >= 0);
	char leaf[16];
	snprintf(leaf, sizeof leaf, "%ld", fd);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, pfd, leaf, buf, sizeof buf - 1,
		   0, 0);
	test_int_eq(n, (long)strlen("/etc/sub"));
	test_str_eq(buf, "/etc/sub");
	test_int_eq(close(pfd), 0);
	test_int_eq(close((int)fd), 0);

	/* Rootfs root itself reads back as "/". */
	long rfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/",
			  O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(rfd >= 0);
	snprintf(link, sizeof link, "/proc/self/fd/%ld", rfd);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link,
		   buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, 1);
	test_str_eq(buf, "/");
	test_int_eq(close((int)rfd), 0);

	/* Bind-source fd: link reads back as the bind DST. */
	const char *bsrc = th_add_bind(&v, "/system");
	int bfd = open(bsrc, O_PATH | O_DIRECTORY | O_CLOEXEC);
	test_true(bfd >= 0);
	snprintf(link, sizeof link, "/proc/self/fd/%d", bfd);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link,
		   buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/system"));
	test_str_eq(buf, "/system");
	test_int_eq(close(bfd), 0);

	/* Outside-view target: kernel bytes pass through verbatim (a
	 * pipe's link text isn't a path at all). */
	int pp[2];
	test_int_eq(pipe(pp), 0);
	snprintf(link, sizeof link, "/proc/self/fd/%d", pp[0]);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link,
		   buf, sizeof buf - 1, 0, 0);
	test_true(n > 5);
	test_true(memcmp(buf, "pipe:", 5) == 0);
	test_int_eq(close(pp[0]), 0);
	test_int_eq(close(pp[1]), 0);

	th_teardown(&v);
}

/* Cross-process exe links must NOT be substituted with the caller's
 * guest exe path. Every tawcroot guest's kernel exe is the same
 * libtawcroot.so, so the handler's readlink-result equality check alone
 * matches for another guest's /proc/<pid>/exe too; the request-path
 * classification has to suppress it (observed in the field: `ls`
 * reading bash's exe link got "/usr/bin/ls"). Simulated here with a
 * forked child (same kernel exe as us) and tawcroot_self_host_path set
 * to our real exe. */
/* A bind of host "/" (`-b /:/host`): every host→guest conversion must
 * keep the separator after the dst — getcwd, relative paths through the
 * cwd, and fd readlinks. */
test(hosted_bind_of_host_root_reverse_translates)
{
	th_view v;
	th_setup(&v, "proc-hostroot");
	test_int_eq(tawcroot_path_add_bind("/", "/host", 0), 0);
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	/* A canonical host dir outside the rootfs: its parent. */
	char want[4200];
	snprintf(want, sizeof want, "/host%s", tawcroot_rootfs_host_path);
	*strrchr(want, '/') = 0;

	test_int_eq(th_sys(TAWC_SYS_chdir, want, 0, 0, 0, 0, 0), 0);
	char buf[4200] = {0};
	long n = th_sys(TAWC_SYS_getcwd, buf, sizeof buf, 0, 0, 0, 0);
	test_str_eq(buf, want);
	test_int_eq(n, (long)strlen(want) + 1);

	/* Relative resolution goes through the same reverse translation. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, ".",
			 O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(fd >= 0);
	char link[64];
	snprintf(link, sizeof link, "/proc/self/fd/%ld", fd);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link, buf,
		   sizeof buf - 1, 0, 0);
	test_str_eq(buf, want);
	test_int_eq(close((int)fd), 0);

	/* The rootfs itself sits under the "/" bind src but wins by the
	 * longer prefix. */
	fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/sub",
		    O_PATH | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
	test_true(fd >= 0);
	snprintf(link, sizeof link, "/proc/self/fd/%ld", fd);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link, buf,
		   sizeof buf - 1, 0, 0);
	test_str_eq(buf, "/etc/sub");
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

test(hosted_readlink_other_process_exe_not_substituted)
{
	th_view v;
	th_setup(&v, "proc-oexe");

	/* Route guest /proc to the host's so /proc/<pid>/exe is reachable
	 * through translation (in production /proc is a bind). */
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	char real_exe[4096];
	long rn = readlink("/proc/self/exe", real_exe, sizeof real_exe - 1);
	test_true(rn > 0);
	real_exe[rn] = 0;
	memcpy(tawcroot_self_host_path, real_exe, (size_t)rn + 1);
	tawcroot_self_host_path_len = (size_t)rn;
	tawcroot_set_guest_exe_path("/usr/bin/guest-prog");

	pid_t child = fork();
	test_true(child >= 0);
	if (child == 0) {
		pause();
		_exit(0);
	}

	/* Another process's exe link: kernel bytes pass through verbatim
	 * (consistent with cross-process /proc in general), no
	 * substitution. */
	char link[64];
	snprintf(link, sizeof link, "/proc/%d/exe", (int)child);
	char buf[4096] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link,
			buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, rn);
	test_str_eq(buf, real_exe);

	/* ... while a non-/proc symlink whose target happens to be our
	 * exe still gets the substitution (that's the surface protecting
	 * readlink("/proc/self/fd/<n>") and O_PATH empty-path reads). */
	char lp[4300];
	snprintf(lp, sizeof lp, "%s/etc/exelink", v.root);
	test_int_eq(symlink(real_exe, lp), 0);
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/etc/exelink",
		   buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/usr/bin/guest-prog"));
	test_str_eq(buf, "/usr/bin/guest-prog");

	/* And our own exe link still synthesizes from the stash. */
	memset(buf, 0, sizeof buf);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/exe",
		   buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/usr/bin/guest-prog"));
	test_str_eq(buf, "/usr/bin/guest-prog");

	test_int_eq(kill(child, SIGKILL), 0);
	test_int_eq(waitpid(child, NULL, 0), child);

	tawcroot_self_host_path[0]  = 0;
	tawcroot_self_host_path_len = 0;
	th_teardown(&v);
}

/* The stashed exe path is canonical however exec spelled it: relative,
 * through rootfs symlinks, or inside a bind. */
test(hosted_guest_exe_path_is_canonical)
{
	th_view v;
	th_setup(&v, "proc-exepath");
	const char *src = th_add_bind(&v, "/opt/b");
	char p[4300];
	snprintf(p, sizeof p, "%s/link", src);
	test_int_eq(symlink("probe.txt", p), 0);

	static const struct { const char *in, *want; } T[] = {
		{ "/lib/probe.so",   "/usr/lib/probe.so" },
		{ "/lib/missing",    "/usr/lib/missing" },
		{ "/opt/b/link",     "/opt/b/probe.txt" },
		{ "./probe.txt",     "/opt/b/probe.txt" },
	};
	test_int_eq(chdir(src), 0);
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		tawcroot_set_guest_exe_path(T[i].in);
		test_str_eq(tawcroot_guest_exe_path, T[i].want);
		test_int_eq((long)tawcroot_guest_exe_path_len,
			    (long)strlen(T[i].want));
	}
	th_teardown(&v);
}

test(hosted_readlink_proc_self_exe_returns_guest_path)
{
	th_view v;
	th_setup(&v, "proc-rdexe");

	tawcroot_set_guest_exe_path("/usr/bin/guest-prog");

	char buf[128] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/exe",
			buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, (long)strlen("/usr/bin/guest-prog"));
	test_str_eq(buf, "/usr/bin/guest-prog");

	/* Truncation contract matches readlink(2): short buffer gets a
	 * partial, non-NUL-padded copy. */
	char tiny[6];
	memset(tiny, 'Z', sizeof tiny);
	n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/exe",
		   tiny, 4, 0, 0);
	test_int_eq(n, 4);
	test_true(memcmp(tiny, "/usr", 4) == 0);
	test_true(tiny[4] == 'Z');  /* untouched past bufsiz */

	tawcroot_set_guest_exe_path(NULL);
	th_teardown(&v);
}

/* open/stat of our exe link reach the guest binary, as readlink and
 * exec already do; the link object itself stays the kernel's. */
test(hosted_open_stat_proc_self_exe_is_guest_binary)
{
	th_view v;
	th_setup(&v, "proc-oexe2");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	struct stat st, want, self;
	char p[4300];
	snprintf(p, sizeof p, "%s/etc/probe", v.root);
	test_int_eq(stat(p, &want), 0);
	test_int_eq(stat("/proc/self/exe", &self), 0);

	/* No stash: the kernel's answer. */
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/proc/self/exe", &st,
			   0, 0, 0), 0);
	test_true(st.st_ino == self.st_ino);

	tawcroot_set_guest_exe_path("/etc/probe");
	char tid_exe[64];
	snprintf(tid_exe, sizeof tid_exe, "/proc/self/task/%ld/exe",
		 (long)gettid());
	const char *names[] = { "/proc/self/exe", "/proc/thread-self/exe",
				tid_exe };
	for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
		long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, names[i], O_RDONLY,
				 0, 0, 0);
		test_true(fd >= 0);
		char buf[32] = {0};
		test_true(read((int)fd, buf, sizeof buf - 1) > 0);
		test_str_eq(buf, "from-rootfs\n");
		test_int_eq(close((int)fd), 0);
		test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, names[i], &st,
				   0, 0, 0), 0);
		test_true(st.st_ino == want.st_ino && st.st_dev == want.st_dev);
	}
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/proc/self/exe", &st,
			   AT_SYMLINK_NOFOLLOW, 0, 0), 0);
	test_true(S_ISLNK(st.st_mode));
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/exe/x",
			   O_RDONLY, 0, 0, 0), TAWC_ENOTDIR);

	tawcroot_set_guest_exe_path(NULL);
	th_teardown(&v);
}

/* --- /proc magic-link containment ---------------------------------------- */

/* `/proc` is bound RW into every rootfs and a path routed into a bind
 * reaches the kernel without our symlink resolution — and the kernel's `/proc/<pid>/root` is
 * the real HOST root (tawcroot never chroots). These tests pin the three
 * outcomes: own-root is rewritten to the guest's root, everything else
 * that resolves out of view is ENOENT, and our own fd links keep
 * working. See check_magic_link / the rewrite loop in path.c. */

test(proc_magic_link_classify_table)
{
	th_view v;
	th_setup(&v, "proc-mlclass");
	/* The reserved rootfs fd is the hidden one. */
	int rfd = tawcroot_rootfs_fd;
	char own_root[64], own_task_fd[64], own_hidden[64], self_hidden[64],
	     ts_hidden[64], zero_hidden[64], mf_hidden[64];
	snprintf(own_root, sizeof own_root, "%d/root", getpid());
	snprintf(own_task_fd, sizeof own_task_fd, "self/task/%d/fd/3", getpid());
	snprintf(own_hidden, sizeof own_hidden, "%d/fd/%d", getpid(), rfd);
	snprintf(self_hidden, sizeof self_hidden, "self/fd/%d", rfd);
	snprintf(ts_hidden, sizeof ts_hidden, "thread-self/fd/%d/x", rfd);
	snprintf(zero_hidden, sizeof zero_hidden, "self/fd/0%d", rfd);
	snprintf(mf_hidden, sizeof mf_hidden, "self/map_files/%d", rfd);
	/* `follow` is the FOLLOW kind; NOFOLLOW only differs on bare links. */
	const struct { const char *suf; long len; int follow, nofollow; } T[] = {
		/* Own root: rewritten, not refused. */
		{ "self/root", 9, TAWCROOT_PROC_MAGIC_ROOT_OWN,
				  TAWCROOT_PROC_MAGIC_NONE },
		{ "self/root/etc/probe", 9, TAWCROOT_PROC_MAGIC_ROOT_OWN,
					    TAWCROOT_PROC_MAGIC_ROOT_OWN },
		{ own_root, (long)strlen(own_root), TAWCROOT_PROC_MAGIC_ROOT_OWN,
						     TAWCROOT_PROC_MAGIC_NONE },
		/* Another process's root, and any cwd: contained. */
		{ "1/root", 6, TAWCROOT_PROC_MAGIC_CONTAIN, TAWCROOT_PROC_MAGIC_NONE },
		{ "self/cwd", 8, TAWCROOT_PROC_MAGIC_CONTAIN, TAWCROOT_PROC_MAGIC_NONE },
		{ "self/cwd/x", 8, TAWCROOT_PROC_MAGIC_CONTAIN,
				   TAWCROOT_PROC_MAGIC_CONTAIN },
		/* Our own fd / map_files: the guest's. Another process's: not. */
		{ "self/fd/3", 9, TAWCROOT_PROC_MAGIC_FD_OWN, TAWCROOT_PROC_MAGIC_NONE },
		{ "thread-self/fd/3/sub", 16, TAWCROOT_PROC_MAGIC_FD_OWN,
					      TAWCROOT_PROC_MAGIC_FD_OWN },
		{ "self/map_files/400000-401000", 28, TAWCROOT_PROC_MAGIC_FD_OWN,
						      TAWCROOT_PROC_MAGIC_NONE },
		{ own_task_fd, (long)strlen(own_task_fd), TAWCROOT_PROC_MAGIC_FD_OWN,
							   TAWCROOT_PROC_MAGIC_NONE },
		{ "1/fd/3", 6, TAWCROOT_PROC_MAGIC_CONTAIN, TAWCROOT_PROC_MAGIC_NONE },
		/* Our reserved fds: absent in every mode and spelling. */
		{ self_hidden, (long)strlen(self_hidden),
		  TAWCROOT_PROC_MAGIC_HIDDEN, TAWCROOT_PROC_MAGIC_HIDDEN },
		{ ts_hidden, (long)strlen(ts_hidden) - 2,
		  TAWCROOT_PROC_MAGIC_HIDDEN, TAWCROOT_PROC_MAGIC_HIDDEN },
		{ own_hidden, (long)strlen(own_hidden),
		  TAWCROOT_PROC_MAGIC_HIDDEN, TAWCROOT_PROC_MAGIC_HIDDEN },
		/* procfs ENOENTs leading zeros anyway. */
		{ zero_hidden, (long)strlen(zero_hidden),
		  TAWCROOT_PROC_MAGIC_HIDDEN, TAWCROOT_PROC_MAGIC_HIDDEN },
		{ mf_hidden, (long)strlen(mf_hidden),
		  TAWCROOT_PROC_MAGIC_FD_OWN, TAWCROOT_PROC_MAGIC_NONE },
		/* Own exe: the guest binary. Another process's: the kernel's. */
		{ "self/exe", 8, TAWCROOT_PROC_MAGIC_EXE_OWN, TAWCROOT_PROC_MAGIC_NONE },
		{ "self/exe/x", 8, TAWCROOT_PROC_MAGIC_EXE_OWN,
				   TAWCROOT_PROC_MAGIC_EXE_OWN },
		{ "1/exe", 5, TAWCROOT_PROC_MAGIC_NONE, TAWCROOT_PROC_MAGIC_NONE },
		/* Not magic links. */
		{ "self/exex", 0, TAWCROOT_PROC_MAGIC_NONE, TAWCROOT_PROC_MAGIC_NONE },
		{ "self/maps", 0, TAWCROOT_PROC_MAGIC_NONE, TAWCROOT_PROC_MAGIC_NONE },
		{ "self/fd",   0, TAWCROOT_PROC_MAGIC_NONE, TAWCROOT_PROC_MAGIC_NONE },
		{ "self/fd/",  0, TAWCROOT_PROC_MAGIC_NONE, TAWCROOT_PROC_MAGIC_NONE },
		{ "self/rootx", 0, TAWCROOT_PROC_MAGIC_NONE, TAWCROOT_PROC_MAGIC_NONE },
		{ "stat",      0, TAWCROOT_PROC_MAGIC_NONE, TAWCROOT_PROC_MAGIC_NONE },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		int k = -1;
		test_int_eq((long)tawcroot_proc_magic_link_classify(T[i].suf, 1, &k),
			    T[i].len);
		test_int_eq(k, T[i].follow);
		k = -1;
		test_int_eq((long)tawcroot_proc_magic_link_classify(T[i].suf, 0, &k),
			    T[i].len);
		test_int_eq(k, T[i].nofollow);
	}
	th_teardown(&v);
}

static int g_status_reads;
static bool count_status_hook(long nr, const long args[6], long *ret)
{
	(void)ret;
	if (nr == TAWC_SYS_openat && strstr((const char *)args[1], "/status"))
		g_status_reads++;
	return false;
}

/* Another process's pid costs a /proc/<n>/status read to tell ours from
 * theirs, and only where ownership matters: never for the link object
 * itself (lstat / readlink), once for a traversal. */
test(hosted_proc_foreign_link_ownership_read_at_most_once)
{
	th_view v;
	th_setup(&v, "proc-ownread");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	tawcroot_test_raw_hook = count_status_hook;

	struct stat st;
	char buf[256];
	g_status_reads = 0;
	(void)th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/proc/1/fd/0", &st,
		     AT_SYMLINK_NOFOLLOW, 0, 0);
	(void)th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/1/root", buf,
		     sizeof buf, 0, 0);
	test_int_eq(g_status_reads, 0);

	/* The bare handler: the rescue wrapper re-runs an EACCES. */
	tawcroot_syscall_args a = { .nr = TAWC_SYS_fstatat, .a = AT_FDCWD,
				    .b = (long)"/proc/1/root", .c = (long)&st };
	(void)tawcroot_dispatch_get(TAWC_SYS_fstatat)(&a, NULL);
	test_int_eq(g_status_reads, 1);

	tawcroot_test_raw_hook = NULL;
	th_teardown(&v);
}

test(hosted_proc_self_root_routes_to_guest_root)
{
	th_view v;
	th_setup(&v, "proc-selfroot");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	/* Traversal answers what a real chroot would: the GUEST root. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/root/etc/probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[32] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-rootfs\n");
	test_int_eq(close((int)fd), 0);

	/* Nested spellings unwind one link per pass. */
	fd = th_sys(TAWC_SYS_openat, AT_FDCWD,
		    "/proc/self/root/proc/self/root/etc/probe", O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	/* The escape. Target a host file that is NOT the rootfs or any
	 * bind — a sibling of the rootfs dir, so the prefix walk can't
	 * component-match it. Before the rewrite this read the host file;
	 * now the name resolves inside the guest's own root and misses. */
	char host_out[4300];
	snprintf(host_out, sizeof host_out, "%s-outside", v.root);
	test_true(rh_write_text(host_out, "from-host\n"));
	test_int_eq(access(host_out, F_OK), 0);  /* the probe is meaningful */

	char esc[4400];
	snprintf(esc, sizeof esc, "/proc/self/root%s", host_out);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, esc, O_RDONLY, 0, 0, 0),
		    TAWC_ENOENT);

	/* Same for a write. The create is aimed at a directory that exists
	 * on the host and not in the guest, so the rewritten name has
	 * nowhere to land and nothing appears on the host. */
	char host_dir[4300], host_esc[4400];
	snprintf(host_dir, sizeof host_dir, "%s-outdir", v.root);
	test_true(rh_mkdir_p(host_dir, 0755));
	snprintf(host_esc, sizeof host_esc, "%s/escaped", host_dir);
	snprintf(esc, sizeof esc, "/proc/self/root%s", host_esc);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, esc,
			   O_WRONLY | O_CREAT, 0644, 0, 0), TAWC_ENOENT);
	test_int_eq(access(host_esc, F_OK), -1);

	test_int_eq(unlink(host_out), 0);
	rh_rmrf(host_dir);

	/* A write THROUGH the link into the view still works — containment
	 * is not a refusal of the shape. */
	fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/root/tmp/inside",
		    O_WRONLY | O_CREAT, 0644, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	char inside[4300];
	snprintf(inside, sizeof inside, "%s/tmp/inside", v.root);
	test_int_eq(access(inside, F_OK), 0);

	th_teardown(&v);
}

/* The link OBJECT is not the thing it points at: NOFOLLOW operations on
 * a bare root link stay kernel-faithful (readlink answers "/", which is
 * what a chroot'd process sees), while FOLLOW lands on the guest root. */
test(hosted_proc_self_root_bare_link)
{
	th_view v;
	th_setup(&v, "proc-rootbare");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	char buf[64] = {0};
	long n = th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/root",
			buf, sizeof buf - 1, 0, 0);
	test_int_eq(n, 1);
	test_str_eq(buf, "/");

	/* FOLLOW: open/stat resolve to the guest root, not the host's. */
	struct stat via_link, guest_root;
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/proc/self/root",
			   &via_link, 0, 0, 0), 0);
	test_int_eq(stat(v.root, &guest_root), 0);
	test_true(via_link.st_dev == guest_root.st_dev);
	test_true(via_link.st_ino == guest_root.st_ino);

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/root",
			 O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(fd >= 0);
	struct stat opened;
	test_int_eq(fstat((int)fd, &opened), 0);
	test_true(opened.st_ino == guest_root.st_ino);
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

test(hosted_proc_other_pid_root_contained)
{
	th_view v;
	th_setup(&v, "proc-otherroot");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	pid_t child = fork();
	test_true(child >= 0);
	if (child == 0) {
		pause();
		_exit(0);
	}

	/* The child's root is the HOST root, and it is not ours, so the
	 * link is resolved and contained rather than rewritten. Naming a
	 * host file outside the view through it must miss. */
	char host_out[4300];
	snprintf(host_out, sizeof host_out, "%s-outside", v.root);
	test_true(rh_write_text(host_out, "from-host\n"));

	char esc[4400];
	snprintf(esc, sizeof esc, "/proc/%d/root%s", (int)child, host_out);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, esc, O_RDONLY, 0, 0, 0),
		    TAWC_ENOENT);
	test_int_eq(unlink(host_out), 0);

	/* But a host path that IS in view stays reachable, deliberately:
	 * containment asks "can the guest name this?", and the rootfs's own
	 * host path names the guest's /etc/probe. It is an alias for an
	 * inode the guest already has, not an escape. */
	snprintf(esc, sizeof esc, "/proc/%d/root%s/etc/probe", (int)child,
		 v.root);
	long alias = th_sys(TAWC_SYS_openat, AT_FDCWD, esc, O_RDONLY, 0, 0, 0);
	test_true(alias >= 0);
	test_int_eq(close((int)alias), 0);

	/* Reading the bare link is unchanged — cross-process /proc stays
	 * kernel-verbatim (notes/tawcroot/status.md "Accepted
	 * syscall-fidelity divergences"). */
	char link[64], buf[64] = {0};
	snprintf(link, sizeof link, "/proc/%d/root", (int)child);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, link,
			   buf, sizeof buf - 1, 0, 0), 1);
	test_str_eq(buf, "/");

	test_int_eq(kill(child, SIGKILL), 0);
	test_int_eq(waitpid(child, NULL, 0), child);
	th_teardown(&v);
}

test(hosted_proc_cwd_link_contained)
{
	th_view v;
	th_setup(&v, "proc-cwdlink");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	/* cwd inside the view: the kernel's own resolution is already
	 * right, so traversal works. */
	char p[4300];
	snprintf(p, sizeof p, "%s/etc", v.root);
	test_int_eq(chdir(p), 0);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/cwd/probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	/* cwd outside the view: refuse rather than hand over the host tree
	 * (same stance as readlink of the cwd link, and as getcwd). */
	test_int_eq(chdir("/"), 0);
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/cwd/etc",
			   O_RDONLY | O_DIRECTORY, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

/* Our own fd links are deliberately NOT contained: the guest already
 * holds the fd, so the link grants nothing new (the same line dirfd
 * resolution draws for out-of-view dirfds). This is also what keeps
 * /dev/stdin, /dev/fd/<n> and process substitution working — a pipe's
 * link text isn't a path at all. */
test(hosted_proc_own_fd_links_not_contained)
{
	th_view v;
	th_setup(&v, "proc-ownfd");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);

	char link[64];
	char buf[32] = {0};

	/* In-view directory fd, resolving through the link. */
	long dfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(dfd >= 0);
	snprintf(link, sizeof link, "/proc/self/fd/%ld/probe", dfd);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, link, O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-rootfs\n");
	test_int_eq(close((int)fd), 0);
	test_int_eq(close((int)dfd), 0);

	/* A pipe: not a path, must not be refused. */
	int pp[2];
	test_int_eq(pipe(pp), 0);
	test_int_eq(write(pp[1], "hi\n", 3), 3);
	snprintf(link, sizeof link, "/proc/self/fd/%d", pp[0]);
	fd = th_sys(TAWC_SYS_openat, AT_FDCWD, link, O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	memset(buf, 0, sizeof buf);
	test_int_eq(read((int)fd, buf, sizeof buf - 1), 3);
	test_str_eq(buf, "hi\n");
	test_int_eq(close((int)fd), 0);
	test_int_eq(close(pp[0]), 0);
	test_int_eq(close(pp[1]), 0);

	/* An fd we hold on an OUT-of-view host file still re-opens through
	 * its own link — the carve-out, stated as a test so a future
	 * tightening has to argue with it. */
	char host[4300];
	snprintf(host, sizeof host, "%s/etc/probe", v.root);
	int hfd = open(host, O_RDONLY | O_CLOEXEC);
	test_true(hfd >= 0);
	snprintf(link, sizeof link, "/proc/self/fd/%d", hfd);
	fd = th_sys(TAWC_SYS_openat, AT_FDCWD, link, O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	test_int_eq(close(hfd), 0);

	th_teardown(&v);
}

/* Resolving THROUGH a magic link is re-translated in view, so a guest
 * `..` link behind it clamps at the root; our reserved fds are absent
 * in every spelling, as a closed fd would be. */
static void expect_root_dir(TestCtx *test_ctx, const th_view *v,
			    const char *path)
{
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, path,
			 O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(fd >= 0);
	struct stat got, root;
	test_int_eq(fstat((int)fd, &got), 0);
	test_int_eq(stat(v->root, &root), 0);
	test_true(got.st_dev == root.st_dev && got.st_ino == root.st_ino);
	test_int_eq(close((int)fd), 0);
}

test(hosted_proc_magic_link_traversal_stays_in_view)
{
	th_view v;
	th_setup(&v, "proc-mltrav");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	test_int_eq(tawcroot_path_add_bind("/dev", "/dev", 0), 0);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "..", AT_FDCWD, "/up1",
			   0, 0, 0), 0);
	int rfd = tawcroot_rootfs_fd;
	int bfd = tawcroot_binds[0].src_fd;
	long gfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(gfd >= 0);
	char p[128];
	struct stat st;
	char buf[64];

	/* A guest fd on the root, every spelling: the root again. */
	const char *own[] = { "/proc/self/fd/%ld/up1", "/proc/thread-self/fd/%ld/up1",
			      "/dev/fd/%ld/up1", "/dev/fd/%ld/up1/up1/." };
	for (size_t i = 0; i < sizeof own / sizeof own[0]; i++) {
		snprintf(p, sizeof p, own[i], gfd);
		expect_root_dir(test_ctx, &v, p);
	}
	snprintf(p, sizeof p, "/proc/%d/fd/%ld/up1", getpid(), gfd);
	expect_root_dir(test_ctx, &v, p);
	test_int_eq(th_sys(TAWC_SYS_chdir, "/", 0, 0, 0, 0, 0), 0);
	expect_root_dir(test_ctx, &v, "/proc/self/cwd/up1");
	expect_root_dir(test_ctx, &v, "/proc/self/root/up1");

	/* A write behind the link lands in the rootfs, not its host parent. */
	snprintf(p, sizeof p, "/proc/self/fd/%ld/up1/escaped", gfd);
	long wfd = th_sys(TAWC_SYS_openat, AT_FDCWD, p,
			  O_WRONLY | O_CREAT | O_EXCL, 0644, 0, 0);
	test_true(wfd >= 0);
	test_int_eq(close((int)wfd), 0);
	char host[4300];
	snprintf(host, sizeof host, "%s/escaped", v.root);
	test_int_eq(unlink(host), 0);

	/* Reserved fds: rootfs and a bind src, through /proc and /dev, as
	 * the leaf, a traversal, and after a guest symlink hop. */
	int resv[] = { rfd, bfd };
	const char *hidden[] = { "/proc/self/fd/%d", "/proc/self/fd/%d/up1",
				 "/proc/thread-self/fd/%d/x", "/dev/fd/%d",
				 "/dev/fd/%d/up1", "/proc/self/fd/%d/" };
	for (size_t r = 0; r < 2; r++) {
		for (size_t i = 0; i < sizeof hidden / sizeof hidden[0]; i++) {
			snprintf(p, sizeof p, hidden[i], resv[r]);
			test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, p,
					   O_RDONLY, 0, 0, 0), TAWC_ENOENT);
			test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, p,
					   O_PATH | O_NOFOLLOW, 0, 0, 0),
				    TAWC_ENOENT);
			test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, p, &st,
					   AT_SYMLINK_NOFOLLOW, 0, 0),
				    TAWC_ENOENT);
			test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, p, &st,
					   0, 0, 0), TAWC_ENOENT);
		}
		snprintf(p, sizeof p, "/proc/self/fd/%d", resv[r]);
		test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, p, buf,
				   sizeof buf, 0, 0), TAWC_ENOENT);
		snprintf(p, sizeof p, "/proc/%d/task/%ld/fd/%d/up1", getpid(),
			 (long)gettid(), resv[r]);
		test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, p, O_RDONLY,
				   0, 0, 0), TAWC_ENOENT);
		snprintf(p, sizeof p, "/proc/self/fd/%d", resv[r]);
		test_int_eq(th_sys(TAWC_SYS_symlinkat, p, AT_FDCWD, "/hop",
				   0, 0, 0), 0);
		test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/hop/up1",
				   O_RDONLY, 0, 0, 0), TAWC_ENOENT);
		test_int_eq(th_sys(TAWC_SYS_unlinkat, AT_FDCWD, "/hop", 0,
				   0, 0, 0), 0);
	}

	/* Dirfd-relative: an fd on /proc/self/fd, then "<n>/x". */
	long pfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/self/fd",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(pfd >= 0);
	snprintf(p, sizeof p, "%d/up1", rfd);
	test_int_eq(th_sys(TAWC_SYS_openat, pfd, p, O_RDONLY, 0, 0, 0),
		    TAWC_ENOENT);
	snprintf(p, sizeof p, "%d", rfd);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, pfd, p, buf, sizeof buf,
			   0, 0), TAWC_ENOENT);
	snprintf(p, sizeof p, "%ld/up1", gfd);
	long via = th_sys(TAWC_SYS_openat, pfd, p, O_RDONLY | O_DIRECTORY,
			  0, 0, 0);
	test_true(via >= 0);
	test_int_eq(close((int)via), 0);
	test_int_eq(close((int)pfd), 0);

	/* Non-reserved leaf re-opens are untouched: a pipe through
	 * /dev/fd (process substitution) and /dev/stdin-style links. */
	int pp[2];
	test_int_eq(pipe(pp), 0);
	test_int_eq(write(pp[1], "hi\n", 3), 3);
	snprintf(p, sizeof p, "/dev/fd/%d", pp[0]);
	long rd = th_sys(TAWC_SYS_openat, AT_FDCWD, p, O_RDONLY, 0, 0, 0);
	test_true(rd >= 0);
	memset(buf, 0, sizeof buf);
	test_int_eq(read((int)rd, buf, sizeof buf), 3);
	test_int_eq(close((int)rd), 0);
	test_int_eq(close(pp[0]), 0);
	test_int_eq(close(pp[1]), 0);
	struct stat in0;
	if (fstat(0, &in0) == 0) {
		test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/dev/stdin",
				   &st, 0, 0, 0), 0);
		test_true(st.st_ino == in0.st_ino && st.st_dev == in0.st_dev);
	}
	memset(buf, 0, sizeof buf);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/dev/stdin", buf,
			   sizeof buf, 0, 0), (long)strlen("/proc/self/fd/0"));

	test_int_eq(close((int)gfd), 0);
	th_teardown(&v);
}

/* `..` right after a magic link climbs from what it names in the view;
 * after anything without a guest name it fails, never reaching the
 * host's parent. */
test(hosted_proc_magic_link_dotdot)
{
	th_view v;
	th_setup(&v, "proc-mldd");
	test_int_eq(tawcroot_path_add_bind("/proc", "/proc", 0), 0);
	test_int_eq(tawcroot_path_add_bind("/dev", "/dev", 0), 0);
	test_int_eq(th_sys(TAWC_SYS_chdir, "/etc", 0, 0, 0, 0, 0), 0);
	long gfd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/sub",
			  O_RDONLY | O_DIRECTORY, 0, 0, 0);
	test_true(gfd >= 0);
	/* Out of view, on any host; its `..` has an etc too. */
	int hfd = open("/sys", O_PATH | O_DIRECTORY | O_CLOEXEC);
	test_true(hfd >= 0);
	int pp[2];
	test_int_eq(pipe(pp), 0);

	expect_root_dir(test_ctx, &v, "/proc/self/root/..");
	expect_root_dir(test_ctx, &v, "/proc/self/root/../../.");
	expect_root_dir(test_ctx, &v, "/proc/self/cwd/..");
	expect_root_dir(test_ctx, &v, "/proc/self/cwd/sub/../../../");
	expect_root_dir(test_ctx, &v, "/proc/self/fd/../../..");
	expect_root_dir(test_ctx, &v, "/proc/self/../../proc/..");
	expect_root_dir(test_ctx, &v, "/dev/..");
	char p[128];
	static const char *const up2[] = {
		"/proc/self/fd/%ld/../..", "/proc/thread-self/fd/%ld/../..",
		"/dev/fd/%ld/../..", "/proc/self/fd/../fd/%ld/../..",
	};
	for (size_t i = 0; i < sizeof up2 / sizeof up2[0]; i++) {
		snprintf(p, sizeof p, up2[i], gfd);
		expect_root_dir(test_ctx, &v, p);
	}

	struct stat st, proc;
	test_int_eq(stat("/proc", &proc), 0);
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/proc/self/..", &st,
			   0, 0, 0), 0);
	test_true(st.st_ino == proc.st_ino && st.st_dev == proc.st_dev);

	const struct { const char *fmt; long fd, err; } T[] = {
		{ "/proc/self/fd/%ld/..",     tawcroot_rootfs_fd, TAWC_ENOENT },
		{ "/dev/fd/%ld/../x",         tawcroot_rootfs_fd, TAWC_ENOENT },
		{ "/proc/self/fd/%ld/..",     hfd,                TAWC_ENOENT },
		{ "/proc/self/fd/%ld/../etc", hfd,                TAWC_ENOENT },
		{ "/proc/self/fd/%ld/..",     pp[0],              TAWC_ENOTDIR },
		{ "/proc/self/fd/%ld/..",     99999,              TAWC_ENOENT },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		snprintf(p, sizeof p, T[i].fmt, T[i].fd);
		long rv = th_sys(TAWC_SYS_fstatat, AT_FDCWD, p, &st, 0, 0, 0);
		if (rv != T[i].err) printf("    row %zu: %s\n", i, p);
		test_int_eq(rv, T[i].err);
	}
	tawcroot_set_guest_exe_path("/etc/probe");
	test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, "/proc/self/exe/..",
			   &st, 0, 0, 0), TAWC_ENOTDIR);
	tawcroot_set_guest_exe_path(NULL);

	test_int_eq(close(pp[0]), 0);
	test_int_eq(close(pp[1]), 0);
	test_int_eq(close(hfd), 0);
	test_int_eq(close((int)gfd), 0);
	test_int_eq(chdir("/"), 0);
	th_teardown(&v);
}

/* The per-thread fd dir lists the same table as /proc/self/fd and must
 * hide tawcroot's reserved fds the same way. */
test(hosted_getdents64_hides_reserved_fds_in_task_fd_dir)
{
	th_view v;
	th_setup(&v, "proc-taskfd");
	char dir[64];
	snprintf(dir, sizeof dir, "/proc/self/task/%ld/fd", (long)gettid());
	int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	test_true(dfd >= 0);

	int saw_self = 0;
	unsigned char buf[4096];
	long n;
	while ((n = th_sys(TAWC_SYS_getdents64, dfd, buf, sizeof buf,
			   0, 0, 0)) > 0) {
		for (long i = 0; i < n;) {
			uint16_t reclen;
			memcpy(&reclen, buf + i + 16, 2);
			int fd = atoi((const char *)buf + i + 19);
			test_false(tawcroot_fd_is_reserved(fd));
			saw_self |= fd == dfd;
			i += reclen;
		}
	}
	test_int_eq(n, 0);
	test_true(saw_self);
	test_int_eq(close(dfd), 0);
	th_teardown(&v);
}

/* --- chroot emulation ---------------------------------------------------- */

test(hosted_chroot_swaps_root_view)
{
	th_view v;
	th_setup(&v, "chroot");

	size_t reserved_before = tawcroot_n_reserved_fds;
	int old_root = tawcroot_rootfs_fd;

	test_int_eq(th_sys(TAWC_SYS_chroot, "/usr", 0, 0, 0, 0, 0), 0);

	/* New view: /usr is the root, so /lib/probe.so is now the real
	 * directory <rootfs>/usr/lib (not the memoized symlink). */
	test_true(tawcroot_rootfs_fd != old_root);
	test_int_eq((long)tawcroot_n_reserved_fds, (long)reserved_before + 1);

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/lib/probe.so",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[16] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "fake-lib\n");
	test_int_eq(close((int)fd), 0);

	/* The old view's /etc is gone. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

test(hosted_chroot_rebuilds_memo_for_new_root)
{
	th_view v;
	th_setup(&v, "chroot-memo");

	/* Give the new root (/usr) its own well-known symlink:
	 * <rootfs>/usr/lib64 -> lib. Created host-side, pre-chroot. */
	char p[4200];
	snprintf(p, sizeof p, "%s/usr/lib64", v.root);
	test_int_eq(symlink("lib", p), 0);

	test_int_eq(th_sys(TAWC_SYS_chroot, "/usr", 0, 0, 0, 0, 0), 0);

	/* /lib64/probe.so must route through the rebuilt memo to
	 * /lib/probe.so inside the new root. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/lib64/probe.so",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[16] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "fake-lib\n");
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

/* The exe is named in the new root, or keeps its name outside it. */
test(hosted_chroot_reanchors_exe_path)
{
	static const struct { const char *exe, *root, *want; } T[] = {
		{ "/usr/lib/probe.so", "/usr",     "/lib/probe.so" },
		{ "/usr/lib/probe.so", "/lib",     "/probe.so" },
		{ "/usr/lib/probe.so", "/",        "/usr/lib/probe.so" },
		{ "/etc/probe",        "/usr",     "/etc/probe" },
		{ "/etc/probe",        "/etc/sub", "/etc/probe" },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		th_view v;
		th_setup(&v, "chroot-exe");
		tawcroot_set_guest_exe_path(T[i].exe);
		test_int_eq(th_sys(TAWC_SYS_chroot, T[i].root, 0, 0, 0, 0, 0),
			    0);
		char buf[64] = {0};
		test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD,
				   "/proc/self/exe", buf, sizeof buf - 1, 0, 0),
			    (long)strlen(T[i].want));
		test_str_eq(buf, T[i].want);
		tawcroot_set_guest_exe_path(NULL);
		th_teardown(&v);
	}
}

test(hosted_chroot_reanchors_binds)
{
	th_view v;
	th_setup(&v, "chroot-bind");
	th_add_bind(&v, "/usr/host");

	/* Pre-chroot: routed under /usr/host. */
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/usr/host/probe.txt",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	test_int_eq(th_sys(TAWC_SYS_chroot, "/usr", 0, 0, 0, 0, 0), 0);

	/* Post-chroot the bind dst is re-anchored to /host. */
	fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/host/probe.txt",
		    O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[16] = {0};
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_str_eq(buf, "from-bind\n");
	test_int_eq(close((int)fd), 0);

	/* The old dst path no longer routes anywhere. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/usr/host/probe.txt",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);

	th_teardown(&v);
}

/* Chroot INTO a bind dst: the new root is the bind src, and a bind
 * nested under the old dst survives, re-anchored. */
test(hosted_chroot_into_bind_keeps_nested_bind)
{
	th_view v;
	th_setup(&v, "chroot-intobind");
	th_add_bind(&v, "/srv/outer");
	const char *inner = th_add_bind(&v, "/srv/outer/inner");
	char p[4300];
	snprintf(p, sizeof p, "%s/only-inner", inner);
	test_true(rh_write_text(p, "inner\n"));

	test_int_eq(th_sys(TAWC_SYS_chroot, "/srv/outer", 0, 0, 0, 0, 0), 0);
	test_int_eq(tawcroot_binds[0].active, 0);
	test_int_eq(tawcroot_binds[1].active, 1);
	test_str_eq(tawcroot_binds[1].dst, "inner");

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/inner/only-inner",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	/* "/" is the outer bind src now. */
	fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/probe.txt", O_RDONLY,
		    0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}

/* A host dir named twice (two binds of one src, a bind src inside the
 * rootfs): the new root's guest name is the one the path took. */
test(hosted_chroot_reanchors_by_route_not_reverse_map)
{
	th_view v;
	th_setup(&v, "chroot-route");
	char src[4300], p[4400];
	snprintf(src, sizeof src, "%s-shared", v.root);
	snprintf(p, sizeof p, "%s/sub", src);
	test_true(rh_mkdir_p(p, 0755));
	test_int_eq(tawcroot_path_add_bind(src, "/a", 0), 0);
	test_int_eq(tawcroot_path_add_bind(src, "/b", 0), 0);
	const char *in = th_add_bind(&v, "/b/sub/in");
	(void)in;

	test_int_eq(th_sys(TAWC_SYS_chroot, "/b/sub", 0, 0, 0, 0, 0), 0);
	test_int_eq(tawcroot_binds[2].active, 1);
	test_str_eq(tawcroot_binds[2].dst, "in");
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/in/probe.txt", O_RDONLY,
			 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);
	th_teardown(&v);
	rh_rmrf(src);

	/* A bind src inside the rootfs, chrooted into by its rootfs name. */
	th_setup(&v, "chroot-route2");
	snprintf(p, sizeof p, "%s/x/sub", v.root);
	test_true(rh_mkdir_p(p, 0755));
	snprintf(src, sizeof src, "%s/x", v.root);
	test_int_eq(tawcroot_path_add_bind(src, "/y", 0), 0);
	th_add_bind(&v, "/x/sub/in");
	test_int_eq(th_sys(TAWC_SYS_chroot, "/x/sub", 0, 0, 0, 0, 0), 0);
	test_int_eq(tawcroot_binds[0].active, 0);
	test_int_eq(tawcroot_binds[1].active, 1);
	test_str_eq(tawcroot_binds[1].dst, "in");
	th_teardown(&v);
}

test(hosted_chroot_bind_outside_new_root_deactivated)
{
	th_view v;
	th_setup(&v, "chroot-bind2");
	th_add_bind(&v, "/mnt/outside");  /* not under /usr */

	test_int_eq(th_sys(TAWC_SYS_chroot, "/usr", 0, 0, 0, 0, 0), 0);

	/* The bind sat outside the new view: deactivated, not routed. */
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD, "/mnt/outside/probe.txt",
			   O_RDONLY, 0, 0, 0), TAWC_ENOENT);
	test_int_eq(tawcroot_binds[0].active, 0);

	th_teardown(&v);
}

/* After a chroot, our root and cwd links answer in the new view, the
 * old root fd is as hidden as the new one, and nothing walks back out. */
test(hosted_chroot_proc_root_cwd_virtualised)
{
	th_view v;
	th_setup(&v, "chroot-proclinks");
	char p[4300];
	snprintf(p, sizeof p, "%s/usr/proc", v.root);
	test_true(rh_mkdir_p(p, 0755));
	snprintf(p, sizeof p, "%s/usr/lib/sub", v.root);
	test_true(rh_mkdir_p(p, 0755));
	test_int_eq(tawcroot_path_add_bind("/proc", "/usr/proc", 0), 0);
	int old_root = tawcroot_rootfs_fd;

	test_int_eq(th_sys(TAWC_SYS_chroot, "/usr", 0, 0, 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_symlinkat, "../../..", AT_FDCWD,
			   "/lib/sub/up3", 0, 0, 0), 0);
	test_int_eq(th_sys(TAWC_SYS_chdir, "/lib/sub", 0, 0, 0, 0, 0), 0);

	char buf[64] = {0};
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/root",
			   buf, sizeof buf - 1, 0, 0), 1);
	test_str_eq(buf, "/");
	memset(buf, 0, sizeof buf);
	test_int_eq(th_sys(TAWC_SYS_readlinkat, AT_FDCWD, "/proc/self/cwd",
			   buf, sizeof buf - 1, 0, 0), (long)strlen("/lib/sub"));
	test_str_eq(buf, "/lib/sub");

	/* Through either link, `..` past the new root clamps at it. */
	struct stat st, nr;
	snprintf(p, sizeof p, "%s/usr", v.root);
	test_int_eq(stat(p, &nr), 0);
	const char *ups[] = { "/proc/self/cwd/up3", "/proc/self/root/lib/sub/up3",
			      "/proc/self/root/proc/self/cwd/up3" };
	for (size_t i = 0; i < sizeof ups / sizeof ups[0]; i++) {
		test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, ups[i], &st,
				   0, 0, 0), 0);
		test_true(st.st_ino == nr.st_ino && st.st_dev == nr.st_dev);
	}
	test_int_eq(th_sys(TAWC_SYS_openat, AT_FDCWD,
			   "/proc/self/root/probe.so", O_RDONLY, 0, 0, 0),
		    TAWC_ENOENT);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD,
			 "/proc/self/root/lib/probe.so", O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	/* Both root fds stay reserved, so both are absent. */
	int roots[] = { old_root, tawcroot_rootfs_fd };
	for (size_t i = 0; i < 2; i++) {
		snprintf(p, sizeof p, "/proc/self/fd/%d/lib", roots[i]);
		test_int_eq(th_sys(TAWC_SYS_fstatat, AT_FDCWD, p, &st, 0,
				   0, 0), TAWC_ENOENT);
	}

	th_teardown(&v);
}

/* Each chroot used to keep its old root reserved; a single-threaded
 * process now gives the slot back, and chroot("/") takes none. */
static int chroot_chain(const char *root, int n)
{
	char p[4400];
	size_t off = (size_t)snprintf(p, sizeof p, "%s", root);
	for (int i = 0; i < n; i++) {
		off += (size_t)snprintf(p + off, sizeof p - off, "/a");
		if (mkdir(p, 0755) != 0) return -1;
	}
	return 0;
}

static long sys_chroot(const char *path)
{
	tawcroot_syscall_args a = { .nr = TAWC_SYS_chroot, .a = (long)path };
	return tawcroot_dispatch_get(TAWC_SYS_chroot)(&a, NULL);
}

static void *sleeper(void *arg)
{
	int *stop = arg;
	while (!__atomic_load_n(stop, __ATOMIC_ACQUIRE)) usleep(1000);
	return NULL;
}

test(hosted_chroot_releases_old_root_slot)
{
	th_view v;
	th_setup(&v, "chroot-slots");
	test_int_eq(chroot_chain(v.root, 100), 0);
	size_t before = tawcroot_n_reserved_fds;

	pid_t pid = fork();
	test_true(pid >= 0);
	if (pid == 0) {
		/* Forked: single-threaded. */
		for (int i = 0; i < 100; i++)
			if (sys_chroot("/a") != 0) _exit(1);
		for (int i = 0; i < 100; i++)
			if (sys_chroot("/") != 0) _exit(2);
		_exit(tawcroot_n_reserved_fds == before + 1 ? 0 : 3);
	}
	int wst = -1;
	test_int_eq(waitpid(pid, &wst, 0), pid);
	test_true(WIFEXITED(wst));
	test_int_eq(WEXITSTATUS(wst), 0);

	/* Another thread might be mid-translation on the old root: kept. */
	int stop = 0;
	pthread_t t;
	test_int_eq(pthread_create(&t, NULL, sleeper, &stop), 0);
	int old = tawcroot_rootfs_fd;
	test_int_eq(sys_chroot("/a"), 0);
	test_true(tawcroot_fd_is_reserved(old));
	test_int_eq(sys_chroot("/"), 0);
	test_int_eq((long)tawcroot_n_reserved_fds, (long)before + 1);
	__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
	test_int_eq(pthread_join(t, NULL), 0);
	th_teardown(&v);
}

/* A translation racing a chroot sees one view or the other: it waits
 * out the swap (paused here in the memo rebuild) rather than finishing
 * on a half-written view. */
static pid_t g_writer_tid;
static int   g_paused, g_reader_go, g_reader_rv = 1, g_reader_saw_pause = -1;

static bool pause_swap_hook(long nr, const long args[6], long *ret)
{
	(void)ret;
	if (nr != TAWC_SYS_readlinkat || gettid() != g_writer_tid ||
	    strcmp((const char *)args[1], "lib") != 0 ||
	    __atomic_load_n(&g_reader_go, __ATOMIC_ACQUIRE))
		return false;
	__atomic_store_n(&g_paused, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&g_reader_go, 1, __ATOMIC_RELEASE);
	usleep(200 * 1000);
	__atomic_store_n(&g_paused, 0, __ATOMIC_RELEASE);
	return false;
}

static void *racing_reader(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&g_reader_go, __ATOMIC_ACQUIRE)) usleep(100);
	tawcroot_syscall_args a = { .nr = TAWC_SYS_openat, .a = AT_FDCWD,
				    .b = (long)"/etc/probe", .c = O_RDONLY };
	long fd = tawcroot_dispatch_get(TAWC_SYS_openat)(&a, NULL);
	g_reader_saw_pause = __atomic_load_n(&g_paused, __ATOMIC_ACQUIRE);
	if (fd >= 0) close((int)fd);
	g_reader_rv = fd < 0 ? (int)fd : 0;
	return NULL;
}

test(hosted_chroot_swap_is_atomic_for_readers)
{
	th_view v;
	th_setup(&v, "chroot-atomic");
	g_reader_go = 0;
	pthread_t t;
	test_int_eq(pthread_create(&t, NULL, racing_reader, NULL), 0);
	g_writer_tid = gettid();
	tawcroot_test_raw_hook = pause_swap_hook;
	test_int_eq(sys_chroot("/usr"), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(pthread_join(t, NULL), 0);
	test_int_eq(g_reader_saw_pause, 0);
	/* The new view: /usr has no etc/. */
	test_int_eq(g_reader_rv, TAWC_ENOENT);
	th_teardown(&v);
}

/* exec's view snapshot waits out the swap too: it gets the new view
 * whole, never the new binds with the old root. */
static struct tawcroot_view_snap g_snap;
static int g_snap_saw_pause = -1;

static void *racing_snapshot(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&g_reader_go, __ATOMIC_ACQUIRE)) usleep(100);
	tawcroot_view_snapshot(&g_snap);
	g_snap_saw_pause = __atomic_load_n(&g_paused, __ATOMIC_ACQUIRE);
	return NULL;
}

test(hosted_chroot_swap_is_atomic_for_exec_snapshot)
{
	th_view v;
	th_setup(&v, "chroot-snap");
	g_reader_go = 0;
	pthread_t t;
	test_int_eq(pthread_create(&t, NULL, racing_snapshot, NULL), 0);
	g_writer_tid = gettid();
	tawcroot_test_raw_hook = pause_swap_hook;
	test_int_eq(sys_chroot("/usr"), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(pthread_join(t, NULL), 0);
	test_int_eq(g_snap_saw_pause, 0);
	test_int_eq((long)g_snap.host_len, (long)tawcroot_rootfs_host_path_len);
	test_str_eq(g_snap.host, tawcroot_rootfs_host_path);
	th_teardown(&v);
}

/* A fork from another thread while the chroot is mid-swap (paused in
 * the memo rebuild, view half-written): the child inherits an odd view
 * sequence with no writer. It rolls the view back to the old root
 * instead of spinning forever. */
static int g_fork_status = -1;

static void *racing_forker(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&g_paused, __ATOMIC_ACQUIRE)) usleep(100);
	pid_t pid = fork();
	if (pid == 0) {
		alarm(5);
		tawcroot_syscall_args a = { .nr = TAWC_SYS_openat,
					    .a = AT_FDCWD,
					    .b = (long)"/etc/probe",
					    .c = O_RDONLY };
		long fd = tawcroot_dispatch_get(TAWC_SYS_openat)(&a, NULL);
		/* With the exe named as before it. */
		if (strcmp(tawcroot_guest_exe_path, "/usr/lib/probe.so"))
			_exit(2);
		/* And the child can chroot afterwards. */
		long cr = sys_chroot("/usr");
		_exit(fd >= 0 && cr == 0 ? 0 : 1);
	}
	int st = -1;
	if (pid > 0) waitpid(pid, &st, 0);
	g_fork_status = st;
	return NULL;
}

test(hosted_chroot_fork_mid_swap_child_rolls_back)
{
	th_view v;
	th_setup(&v, "chroot-fork");
	tawcroot_set_guest_exe_path("/usr/lib/probe.so");
	g_reader_go = 0;
	g_paused = 0;
	pthread_t t;
	test_int_eq(pthread_create(&t, NULL, racing_forker, NULL), 0);
	g_writer_tid = gettid();
	tawcroot_test_raw_hook = pause_swap_hook;
	test_int_eq(sys_chroot("/usr"), 0);
	tawcroot_test_raw_hook = NULL;
	test_int_eq(pthread_join(t, NULL), 0);
	test_true(WIFEXITED(g_fork_status));
	test_int_eq(WEXITSTATUS(g_fork_status), 0);
	test_str_eq(tawcroot_guest_exe_path, "/lib/probe.so");
	tawcroot_set_guest_exe_path(NULL);
	th_teardown(&v);
}

test(hosted_chroot_failure_leaves_view_untouched)
{
	th_view v;
	th_setup(&v, "chroot-fail");

	int old_root = tawcroot_rootfs_fd;
	size_t reserved_before = tawcroot_n_reserved_fds;

	test_int_eq(th_sys(TAWC_SYS_chroot, "/no/such/dir", 0, 0, 0, 0, 0),
		    TAWC_ENOENT);
	test_int_eq(th_sys(TAWC_SYS_chroot, "/etc/probe", 0, 0, 0, 0, 0),
		    TAWC_ENOTDIR);
	test_int_eq(th_sys(TAWC_SYS_chroot, 0x1000L, 0, 0, 0, 0, 0),
		    TAWC_EFAULT);

	test_int_eq(tawcroot_rootfs_fd, old_root);
	test_int_eq((long)tawcroot_n_reserved_fds, (long)reserved_before);
	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/etc/probe",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	test_int_eq(close((int)fd), 0);

	th_teardown(&v);
}
