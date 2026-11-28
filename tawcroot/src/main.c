/* tawcroot entry point — argv dispatch + parent flow.
 *
 * `_start` (arch/<arch>_stub.S) tail-calls into `tawcroot_main`. From here
 * the production build parses the CLI and dispatches.
 *
 * Production CLI (must stay tight — anything reachable here is a
 * supported surface):
 *   tawcroot [-s] -r ROOTFS [-b SRC:DST[:ro]]... -- CMD [ARGS...]
 *     Opens the rootfs, builds the bind table, installs handler and
 *     filter, then execs CMD inside the view like a guest execve. An
 *     unrunnable CMD exits 127 (not found) / 126. `-s` starts a new
 *     session first.
 *   tawcroot --exec-child <fd>
 *     The re-exec target of every guest execve (exec_handler.c):
 *     loads the guest described by the exec_state memfd <fd>.
 *
 * Testhost-only diagnostic argv (gated behind TAWCROOT_TESTHOST so
 * production never exposes it):
 *   tawcroot-testhost --exec-via-handler [--argv0=NAME] PATH [ARGS...]
 *     The guest-execve path (exec_state memfd, re-exec into
 *     --exec-child) called directly, without a seccomp trap. A failed
 *     exec exits 100 + errno.
 *
 * The cleat test runner (`build/tawcroot-host/tests`) execs
 * `tawcroot-testhost` for these and for handler-layer smoke. See
 * notes/tawcroot/testing.md "Testing strategy".
 */

#include <stdint.h>

#include <signal.h>
#include <sys/prctl.h>

#include "tawcroot.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "exec_handler.h"
#include "filter.h"
#include "io.h"
#include "linkstore.h"
#include "loader_exec.h"
#include "path.h"
#include "proctitle.h"
#include "raw_sys.h"
#include "supervisor.h"
#include "stack_budget.h"

/* Init-only: runs on tawcroot's own full-size stack, never on a
 * guest thread's stack. */
TAWCROOT_FRAME_CAP_EXEMPT

#ifdef TAWCROOT_TESTHOST
int tawcroot_testhost_main(int argc, char **argv);
#endif

/* Bind the top-level tawcroot to its launcher (the app's exec
 * broker): SIGKILL us when it dies, and exit if it already died before
 * PDEATHSIG was armed. Not for --exec-child: gpgme's posix_spawn
 * double-fork deliberately reparents the worker to init (the orphan
 * check would kill it), and a PDEATHSIG armed before the intermediate
 * exits kills it mid-startup ("missing required signature" in pacman).
 * App death or force-stop still kills every process of the app uid. */
static void bind_top_level_to_parent(void)
{
	(void)tawc_prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
	if (tawc_getppid() == 1) tawc_exit_group(0);
}

/* Android apps inherit SIGHUP ignored from zygote, and ignored
 * dispositions survive exec — so a terminal hangup (or bash passing
 * one on to its jobs) would reach nothing. Guests expect the default,
 * as under a desktop login. Top-level only: an `--exec-child` carries
 * the guest's own choice (`nohup`). */
static void reset_android_sighup(void)
{
	/* Kernel sigaction layout, all zero = SIG_DFL, no flags/mask. */
	struct { unsigned long handler, flags, restorer, mask; } sa = { 0 };
	(void)tawc_rt_sigaction(SIGHUP, &sa, NULL, 8);
}

/* Locate envp by walking past argv's NULL terminator on the kernel-
 * built initial stack. _start hands us argc/argv but not envp — we
 * recover it here. argv[argc] is NULL; envp = &argv[argc + 1]. */
static char **derive_envp(int argc, char **argv)
{
	return argv + argc + 1;
}

/* The kernel's auxv sits just past envp's NULL terminator. */
static void capture_host_auxv(int argc, char **argv)
{
	char **envp = derive_envp(argc, argv);
	while (*envp) envp++;
	tawcroot_loader_set_host_auxv(envp + 1);
}

/* `--exec-child <fd>`: a bare decimal, else -1. Testhost's smoke
 * child uses `--exec-child --state-fd=<n>`, which must not parse. */
static long parse_fd(const char *s)
{
	if (!s || !*s) return -1;
	long v = 0;
	for (const char *p = s; *p; p++) {
		if (*p < '0' || *p > '9') return -1;
		v = v * 10 + (*p - '0');
		if (v > 0x7fffffff) return -1;
	}
	return v;
}

static __attribute__((noreturn)) void usage(int code)
{
#ifdef TAWCROOT_TESTHOST
	tawc_io_str("tawcroot-testhost: usage:\n"
	            "  tawcroot-testhost                         (foundation smoke)\n"
	            "  tawcroot-testhost --exec-via-handler [--argv0=NAME] PATH [ARGS...]\n"
	            "  tawcroot-testhost --exec-child <fd>       (handler re-exec target)\n"
	            "  tawcroot-testhost -r ROOTFS [-b SRC:DST[:ro]]...\n");
#else
	tawc_io_str("tawcroot: usage:\n"
	            "  tawcroot [-s] -r ROOTFS [-b SRC:DST[:ro]]... -- CMD [ARGS...]\n"
	            "  tawcroot --exec-child <fd>\n");
#endif
	tawc_exit_group(code);
	__builtin_unreachable();
}

#ifndef TAWCROOT_TESTHOST
/* Parse "src:dst[:ro]" into a NUL-terminated `src_buf`, a NUL-
 * terminated `dst_buf`, and the read-only flag. A third colon-field
 * must be exactly "ro" (else the malformed-spec -EINVAL → exit 84).
 * Unambiguous by construction on the app path: ExternalBind rejects
 * ':' in bind paths because they travel as `-b src:dst`. Returns
 * 0 / -EINVAL. Exported for the cleat unit table (tawcroot.h). */
long tawcroot_parse_bind_spec(const char *spec, char *src_buf, size_t src_cap,
                              char *dst_buf, size_t dst_cap, int *ro_out)
{
	size_t i = 0;
	while (spec[i] && spec[i] != ':' && i + 1 < src_cap) {
		src_buf[i] = spec[i];
		i++;
	}
	if (spec[i] != ':') return -22;
	src_buf[i] = 0;

	const char *dst = spec + i + 1;
	size_t j = 0;
	while (dst[j] && dst[j] != ':' && j + 1 < dst_cap) {
		dst_buf[j] = dst[j];
		j++;
	}
	if (j == 0) return -22;
	dst_buf[j] = 0;

	*ro_out = 0;
	if (dst[j] == ':') {
		if (!tawc_streq(dst + j + 1, "ro")) return -22;
		*ro_out = 1;
	} else if (dst[j] != 0) {
		return -22;  /* dst overran dst_cap */
	}
	return 0;
}

/* The top-level entry's part of the bootstrap: parse -r/-b, run
 * tawcroot_supervisor_init, then no_new_privs and the seccomp filter
 * (both carry over execve). Exit codes: 80 (-r not absolute), 84 (bad
 * -b), 86 (no_new_privs), 88 (filter install), 89 (too many traps);
 * supervisor.h has 90..95. */
static void prod_rootfs_init(const char *rootfs,
                             const char *const *bind_specs, size_t n_binds)
{
	if (!rootfs || rootfs[0] != '/') {
		tawc_io_str("tawcroot: -r ROOTFS must be an absolute path\n");
		tawc_exit_group(80);
	}

	/* Static: the bind table keeps these pointers. */
	static char          bind_src_buf[TAWCROOT_MAX_BINDS][1024];
	static char          bind_dst_buf[TAWCROOT_MAX_BINDS][1024];
	static const char   *bind_src[TAWCROOT_MAX_BINDS];
	static const char   *bind_dst[TAWCROOT_MAX_BINDS];
	static unsigned char bind_ro[TAWCROOT_MAX_BINDS];
	for (size_t i = 0; i < n_binds; i++) {
		int ro = 0;
		if (tawcroot_parse_bind_spec(bind_specs[i], bind_src_buf[i],
		                             sizeof bind_src_buf[i],
		                             bind_dst_buf[i],
		                             sizeof bind_dst_buf[i], &ro) < 0) {
			tawc_io_str("tawcroot: malformed -b spec: ");
			tawc_io_str(bind_specs[i]);
			tawc_io_str("\n");
			tawc_exit_group(84);
		}
		bind_src[i] = bind_src_buf[i];
		bind_dst[i] = bind_dst_buf[i];
		bind_ro[i]  = (unsigned char)ro;
	}

	/* Hardlink-emulation store: `tawcroot` next to the rootfs
	 * (distros/<id>/{rootfs,tawcroot}). Off for an overlong path;
	 * links then fall back to symlink emulation. */
	static char store_path[4096];
	const char *store = 0;
	{
		long n = tawc_str_copy(store_path, sizeof store_path, rootfs);
		if (n > 0) {
			/* Strip trailing '/', truncate to the parent dir
			 * (keeping its '/'), append the store name. */
			size_t parent = (size_t)n;
			while (parent > 1 && store_path[parent - 1] == '/')
				parent--;
			while (parent > 0 && store_path[parent - 1] != '/')
				parent--;
			store_path[parent] = 0;
			size_t pos = parent;
			if (parent > 0 &&
			    tawc_str_append(store_path, sizeof store_path,
					    &pos, "tawcroot") == 0)
				store = store_path;
		}
	}

	struct tawcroot_supervisor_args sa = {
		.rootfs_host_path = rootfs,
		.bind_src         = bind_src,
		.bind_dst         = bind_dst,
		.bind_ro          = bind_ro,
		.n_binds          = n_binds,
		.store_host_path  = store,
		/* No inherited shm at top-level entry. */
		.shm_names        = 0,
		.shm_fds          = 0,
		.n_shm            = 0,
	};
	tawcroot_supervisor_init(&sa);

	/* Age-gated stray-temp sweep — top-level entry only (--exec-child
	 * runs per guest exec, and guests from OTHER sessions may still
	 * hold live temps; see linkstore.h). */
	tawcroot_linkstore_tmp_sweep();

	/* PR_SET_NO_NEW_PRIVS is sticky: set once, inherited by every
	 * fork+execve descendant including the --exec-child re-exec.
	 * Filter install needs it. */
	long nnp = tawcroot_set_no_new_privs();
	if (nnp != 0) tawc_exit_group(86);

	/* Feed the filter generator from the dispatch table — single
	 * source of truth for the trap set. */
	int trap_nrs[256];
	const size_t trap_cap = sizeof trap_nrs / sizeof trap_nrs[0];
	size_t n_traps = tawcroot_dispatch_trap_list(trap_nrs, trap_cap);
	/* trap_list returns the *true* count even when the buffer was
	 * truncated. Passing that uncapped count to install_filter would
	 * be an OOB read; abort instead so growth past trap_cap is
	 * surfaced loudly rather than silently corrupting the filter. */
	if (n_traps > trap_cap) {
		tawc_io_str("tawcroot: too many trapped syscalls (");
		tawc_io_dec((long)n_traps);
		tawc_io_str("); bump trap_nrs[]\n");
		tawc_exit_group(89);
	}
	long flt = tawcroot_install_filter(trap_nrs, n_traps);
	if (flt != 0) tawc_exit_group(88);
}
#endif  /* !TAWCROOT_TESTHOST */

/* The entry shapes sharing `_start`. */
enum tawcroot_entry {
	ENTRY_PROD,             /* production: -r ROOTFS [-b ...] -- CMD     */
	ENTRY_EXEC_CHILD,       /* --exec-child <fd> (same-process re-exec)  */
#ifdef TAWCROOT_TESTHOST
	ENTRY_EXEC_VIA_HANDLER, /* --exec-via-handler PATH ARGS (handler dx) */
	ENTRY_TESTHOST,         /* smoke driver / phase suites               */
#endif
	ENTRY_USAGE_ERROR,      /* malformed CLI                             */
};

static enum tawcroot_entry classify_entry(int argc, char **argv)
{
	if (argc < 2) {
#ifdef TAWCROOT_TESTHOST
		return ENTRY_TESTHOST;       /* smoke parent — no argv flags */
#else
		return ENTRY_USAGE_ERROR;
#endif
	}

	if (tawc_streq(argv[1], "--exec-child")) {
		if (argc >= 3 && parse_fd(argv[2]) >= 0) return ENTRY_EXEC_CHILD;
#ifdef TAWCROOT_TESTHOST
		return ENTRY_TESTHOST;
#else
		return ENTRY_USAGE_ERROR;
#endif
	}

#ifdef TAWCROOT_TESTHOST
	if (tawc_streq(argv[1], "--exec-via-handler")) return ENTRY_EXEC_VIA_HANDLER;
	return ENTRY_TESTHOST;
#else
	return ENTRY_PROD;
#endif
}

#ifndef TAWCROOT_TESTHOST
__attribute__((noreturn)) static void prod_main(int argc, char **argv)
{
	const char *rootfs = 0;
	const char *bind_specs[TAWCROOT_MAX_BINDS];
	size_t      n_binds   = 0;
	int         cmd_start = -1;
	int         new_session = 0;

	int i = 1;
	while (i < argc) {
		if (tawc_streq(argv[i], "--")) { cmd_start = i + 1; break; }
		if (tawc_streq(argv[i], "-s")) {
			new_session = 1;
			i++;
		} else if (tawc_streq(argv[i], "-r")) {
			if (i + 1 >= argc) usage(2);
			rootfs = argv[++i];
			i++;
		} else if (tawc_streq(argv[i], "-b")) {
			if (i + 1 >= argc) usage(2);
			if (n_binds >= TAWCROOT_MAX_BINDS) {
				tawc_io_str("tawcroot: too many -b binds\n");
				tawc_exit_group(2);
			}
			bind_specs[n_binds++] = argv[++i];
			i++;
		} else {
			tawc_io_str("tawcroot: unknown option: ");
			tawc_io_str(argv[i]);
			tawc_io_str("\n");
			usage(2);
		}
	}
	if (!rootfs || cmd_start < 0 || cmd_start >= argc) usage(2);

	/* `-s` replaces a `/system/bin/setsid` prefix: toybox 0.8.3-0.8.5
	 * (Android 11/12) always forks there and the parent exits 0, so the
	 * launcher loses the guest (and bind_top_level_to_parent then sees
	 * us orphaned). EPERM (already a session leader) is fine. */
	if (new_session) (void)tawc_setsid();

	prod_rootfs_init(rootfs, bind_specs, n_binds);

	/* CMD runs like any guest execve: same checks, same loader. */
	long rc = tawcroot_exec_handler_perform(
		argv[cmd_start], (const char *const *)(argv + cmd_start),
		(const char *const *)derive_envp(argc, argv));
	tawc_io_str("tawcroot: cannot exec ");
	tawc_io_str(argv[cmd_start]);
	tawc_io_str(": errno ");
	tawc_io_dec(-rc);
	tawc_io_str("\n");
	/* Shell convention: 127 not found, 126 found but not runnable. */
	tawc_exit_group(rc == TAWC_ENOENT ? 127 : 126);
}
#endif

void tawcroot_main(int argc, char **argv)
{
	/* Record the kernel arg region before anything else touches argv;
	 * the loader rewrites it into the guest's cmdline at jump time. */
	tawcroot_proctitle_stash(argc, argv);

	enum tawcroot_entry entry = classify_entry(argc, argv);

	if (entry != ENTRY_EXEC_CHILD) {
		bind_top_level_to_parent();
		reset_android_sighup();
	}

	switch (entry) {
		case ENTRY_USAGE_ERROR:
			usage(2);

		case ENTRY_EXEC_CHILD:
			capture_host_auxv(argc, argv);
			tawcroot_loader_exec_child((int)parse_fd(argv[2]));

#ifdef TAWCROOT_TESTHOST
		case ENTRY_EXEC_VIA_HANDLER: {
			if (argc < 3) usage(2);
			capture_host_auxv(argc, argv);
			/* Testhost-only: `--argv0=NAME PATH ARGS...` execs PATH
			 * with argv[0] = NAME, so tests can exercise the
			 * argv[0]-passthrough contract (login-shell "-sh",
			 * busybox dispatch, exec -a). Rewriting argv[pi] in
			 * place hands perform() a normally-shaped argv whose
			 * slot 0 differs from the exec path. */
			int pi = 2;
			const char *exec_path = argv[2];
			if (tawc_starts_with(argv[2], "--argv0=")) {
				if (argc < 4) usage(2);
				pi = 3;
				exec_path = argv[3];
				argv[3] = argv[2] + (sizeof "--argv0=" - 1);
			}
			long rc = tawcroot_exec_handler_perform(
				exec_path,
				(const char *const *)(argv + pi),
				(const char *const *)derive_envp(argc, argv));
			tawc_exit_group(100 + (int)-rc);
		}

		case ENTRY_TESTHOST: {
			capture_host_auxv(argc, argv);
			int rc = tawcroot_testhost_main(argc, argv);
			tawc_exit_group(rc);
		}
#endif

		case ENTRY_PROD:
#ifdef TAWCROOT_TESTHOST
			tawc_exit_group(2);  /* unreachable */
#else
			capture_host_auxv(argc, argv);
			prod_main(argc, argv);
#endif
	}
	/* All cases above are noreturn-equivalent. */
	__builtin_unreachable();
}
