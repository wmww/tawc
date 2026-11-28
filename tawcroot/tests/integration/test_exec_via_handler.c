/* The guest-execve path end to end, via testhost's
 * `--exec-via-handler`: prepare the exec_state memfd, execveat
 * /proc/self/exe as `--exec-child <fd>`, load the guest. Same code as
 * a trapped execve, minus the trap.
 */

#include <cleat/test.h>
#include <cleat/subproc.h>
#include <stc/cstr.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "exec_state.h"
#include "loader_elf.h"

#ifndef TAWCROOT_TEST_TMPDIR
# define TAWCROOT_TEST_TMPDIR "/tmp"
#endif

#ifndef TAWCROOT_TESTHOST_BIN
# error "TAWCROOT_TESTHOST_BIN must be defined"
#endif
#ifndef TAWCROOT_STATIC_EXIT42_BIN
# error "TAWCROOT_STATIC_EXIT42_BIN must be defined"
#endif
#ifndef TAWCROOT_DYNAMIC_EXIT42_BIN
# error "TAWCROOT_DYNAMIC_EXIT42_BIN must be defined"
#endif
#ifndef TAWCROOT_DYNAMIC_ARGV_CHECK_BIN
# error "TAWCROOT_DYNAMIC_ARGV_CHECK_BIN must be defined"
#endif
#ifndef TAWCROOT_DYNAMIC_BIG_STACK_BIN
# error "TAWCROOT_DYNAMIC_BIG_STACK_BIN must be defined"
#endif

static int run(const char *const *extra_args)
{
	VecStr cmd = c_init(vec_str, {TAWCROOT_TESTHOST_BIN});
	for (const char *const *p = extra_args; *p; p++) {
		vec_str_push(&cmd, *p);
	}
	int rc = -1;
	FailableResult res = run_subproc((SubprocArgs){
		.vec_cmd = cmd, .exit_code = &rc
	});
	failable_result_drop(&res);
	return rc;
}

/* Run `script` under /bin/sh -c — for tests that need a wrapper shell
 * around the testhost invocation (e.g. to inject an env var). */
static int run_sh(const char *script)
{
	VecStr cmd = c_init(vec_str, {"/bin/sh", "-c"});
	vec_str_push(&cmd, script);
	int rc = -1;
	FailableResult res = run_subproc((SubprocArgs){
		.vec_cmd = cmd, .exit_code = &rc
	});
	failable_result_drop(&res);
	return rc;
}

test(exec_via_handler_static_exit42)
{
	const char *args[] = { "--exec-via-handler",
	                       TAWCROOT_STATIC_EXIT42_BIN, NULL };
	test_int_eq(run(args), 42);
}

test(exec_via_handler_dynamic_exit42)
{
	const char *args[] = { "--exec-via-handler",
	                       TAWCROOT_DYNAMIC_EXIT42_BIN, NULL };
	test_int_eq(run(args), 42);
}

/* argc/argv/envp survive ld.so and __libc_start_main. */
test(exec_via_handler_dynamic_argv_envp)
{
	static char script[512];
	snprintf(script, sizeof script,
	         "TAWC_TEST=ok exec '%s' --exec-via-handler '%s' alpha beta",
	         TAWCROOT_TESTHOST_BIN, TAWCROOT_DYNAMIC_ARGV_CHECK_BIN);
	test_int_eq(run_sh(script), 42);
}

/* A 380 KiB stack frame probed page by page (-fstack-clash-protection,
 * like coreutils wc) fits the guest stack. */
test(exec_via_handler_dynamic_big_stack)
{
	const char *args[] = { "--exec-via-handler",
	                       TAWCROOT_DYNAMIC_BIG_STACK_BIN, NULL };
	test_int_eq(run(args), 42);
}

test(exec_via_handler_system_bin_true)
{
	const char *args[] = { "--exec-via-handler", "/bin/true", NULL };
	test_int_eq(run(args), 0);
}

/* Write `n` bytes to a fresh temp file with `mode`; returns the path
 * in a static buffer (one outstanding at a time). */
static const char *make_file(const char *suffix, const void *data, size_t n,
                             mode_t mode)
{
	static char path[256];
	snprintf(path, sizeof path, "%s/tawcroot-classify-%s",
	         TAWCROOT_TEST_TMPDIR, suffix);
	(void)unlink(path);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0) return NULL;
	if (write(fd, data, n) != (ssize_t)n) { close(fd); return NULL; }
	close(fd);
	return path;
}

static const char *make_exec_file(const char *suffix, const char *contents)
{
	return make_file(suffix, contents, strlen(contents), 0755);
}

/* An ELF64 header that parses, for the other machine. */
static size_t wrong_arch_elf(unsigned char *eh)
{
	memset(eh, 0, 64);
	memcpy(eh, "\x7f" "ELF\x02\x01\x01", 7);
	uint16_t wrong = (TAWC_EM_HOST == TAWC_EM_X86_64)
		? TAWC_EM_AARCH64 : TAWC_EM_X86_64;
	eh[16] = 2;                          /* e_type = ET_EXEC */
	eh[18] = (unsigned char)(wrong & 0xff);
	eh[19] = (unsigned char)(wrong >> 8);
	eh[20] = 1;                          /* e_version */
	eh[32] = 64;                         /* e_phoff */
	eh[54] = 56;                         /* e_phentsize */
	eh[56] = 1;                          /* e_phnum */
	return 64;
}

/* A host-machine ET_EXEC with `nloads` PT_LOADs and, when `interp` is
 * set, a PT_INTERP of `interp_n` bytes of it. Never meant to run. */
static size_t synth_elf(unsigned char *buf, int nloads, const char *interp,
                        size_t interp_n)
{
	memset(buf, 0, 4096);
	tawc_elf64_ehdr *eh = (tawc_elf64_ehdr *)buf;
	memcpy(eh->e_ident, "\x7f" "ELF\x02\x01\x01", 7);
	eh->e_type = TAWC_ET_EXEC;
	eh->e_machine = TAWC_EM_HOST;
	eh->e_version = 1;
	eh->e_entry = 0x400000;
	eh->e_phoff = sizeof *eh;
	eh->e_phentsize = sizeof(tawc_elf64_phdr);
	eh->e_phnum = (uint16_t)(nloads + (interp ? 1 : 0));
	tawc_elf64_phdr *ph = (tawc_elf64_phdr *)(buf + sizeof *eh);
	size_t end = sizeof *eh + eh->e_phnum * sizeof *ph;
	if (interp) {
		ph->p_type = TAWC_PT_INTERP;
		ph->p_offset = end;
		ph->p_filesz = interp_n;
		memcpy(buf + end, interp, interp_n);
		end += interp_n;
		ph++;
	}
	for (int i = 0; i < nloads; i++, ph++) {
		ph->p_type = TAWC_PT_LOAD;
		ph->p_flags = 5;  /* R|X */
		ph->p_vaddr = 0x400000 + (uint64_t)i * 0x10000;
		ph->p_filesz = ph->p_memsz = 0x100;
		ph->p_align = 0x1000;
	}
	return end;
}

/* A failed exec must come back as execve(2)'s errno with the caller
 * intact (testhost exits 100 + errno), never as a post-commit loader
 * death: shells key off the errno (ENOEXEC runs `sh file`). */
test(exec_via_handler_failures_return_kernel_errno)
{
	static unsigned char xarch[64];
	size_t xarch_n = wrong_arch_elf(xarch);
	static const char text[] = "this is not a program\n";
	static const char script[] = "#!/bin/sh\n";
	static const char badinterp[] = "#!/no/such/interpreter/here\necho\n";
	static const char nointerp[] = "#!\n";
	static unsigned char no_ld[4096], loads17[4096], unterm[4096];
	static unsigned char text_ld[4096];
	static const char missing[] = "/no/such/ld.so";
	size_t no_ld_n = synth_elf(no_ld, 1, missing, sizeof missing);
	size_t loads17_n = synth_elf(loads17, 17, NULL, 0);
	size_t unterm_n = synth_elf(unterm, 1, missing, sizeof missing - 1);
	/* PT_INTERP naming a text file. */
	const char *tp = make_exec_file("textld", text);
	test_true(tp != NULL);
	static char text_ld_path[256];
	snprintf(text_ld_path, sizeof text_ld_path, "%s", tp);
	size_t text_ld_n = synth_elf(text_ld, 1, text_ld_path,
	                             strlen(text_ld_path) + 1);
	const struct {
		const char *name;   /* temp file suffix, or an absolute path */
		const void *data;
		size_t      n;
		mode_t      mode;
		int         err;
	} cases[] = {
		{ "/this/path/does/not/exist/promise", NULL, 0, 0, ENOENT },
		{ "/etc", NULL, 0, 0, EACCES },
		{ "noexec", script, sizeof script - 1, 0644, EACCES },
		{ "text", text, sizeof text - 1, 0755, ENOEXEC },
		{ "xarch", xarch, xarch_n, 0755, ENOEXEC },
		{ "badinterp", badinterp, sizeof badinterp - 1, 0755, ENOENT },
		{ "nointerp", nointerp, sizeof nointerp - 1, 0755, ENOEXEC },
		/* binfmt_elf's checks, before the point of no return. */
		{ "no_ld", no_ld, no_ld_n, 0755, ENOENT },
		{ "unterm_interp", unterm, unterm_n, 0755, ENOEXEC },
		{ "text_ld", text_ld, text_ld_n, 0755, ENOEXEC },
		/* Over the loader's PT_LOAD cap (the kernel has none). */
		{ "loads17", loads17, loads17_n, 0755, ENOEXEC },
	};
	for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		const char *p = cases[i].name;
		if (p[0] != '/')
			p = make_file(p, cases[i].data, cases[i].n, cases[i].mode);
		test_true(p != NULL);
		const char *args[] = { "--exec-via-handler", p, NULL };
		printf("  %s\n", cases[i].name);
		test_int_eq(run(args), 100 + cases[i].err);
		if (cases[i].name[0] != '/') (void)unlink(p);
	}
	(void)unlink(text_ld_path);
}

test(exec_via_handler_sets_comm_and_cmdline)
{
	/* Kernel-visible identity must match the guest after the dance:
	 * comm = basename of the exec path (PR_SET_NAME at the loader
	 * jump), cmdline = the guest argv NUL-joined (in-place arg-region
	 * rewrite; prefix match because the script text is itself the
	 * last argv entry). Pre-fix both read as the re-exec protocol
	 * ("tawcroot --exec-child <fd>" / comm "<fd>"), so pgrep/pkill/ps
	 * couldn't identify any guest process. */
	const char *script =
		"[ \"$(cat /proc/$$/comm)\" = sh ] || exit 7; "
		"case \"$(tr '\\0' ' ' < /proc/$$/cmdline)\" in "
		"'/bin/sh -c '*) exit 42;; *) exit 8;; esac";
	const char *args[] = { "--exec-via-handler", "/bin/sh", "-c",
	                       script, NULL };
	test_int_eq(run(args), 42);
}

test(exec_via_handler_custom_argv0_passthrough)
{
	/* Caller argv[0] reaches the guest verbatim — on the synthesized
	 * stack ($0) and in the kernel cmdline — while comm stays the
	 * exec-path basename, exactly like a real execve. Login shells'
	 * "-sh", busybox applet dispatch, and `exec -a` all depend on
	 * this. Pre-fix the loader replaced argv[0] with the exec path
	 * (it smuggled the script path through slot 0 for shebangs). */
	const char *script =
		"[ \"$0\" = customsh0 ] || exit 7; "
		"[ \"$(cat /proc/$$/comm)\" = sh ] || exit 8; "
		"case \"$(tr '\\0' ' ' < /proc/$$/cmdline)\" in "
		"'customsh0 -c '*) exit 42;; *) exit 9;; esac";
	const char *args[] = { "--exec-via-handler", "--argv0=customsh0",
	                       "/bin/sh", "-c", script, NULL };
	test_int_eq(run(args), 42);
}

test(exec_via_handler_cmdline_exact_length)
{
	/* The arg region is sized to the byte: prepare() computes the
	 * post-shebang NUL-joined argv length and shrinks the proctitle
	 * by the "--exec-child <fd>" protocol overhead, so the rewritten
	 * cmdline ends exactly at the last argument's NUL. tr maps NULs
	 * to '|': an exact region ends "...#end|"; any trailing slack
	 * would end "...||" (the earlier slack-padded sizing left ~17). */
	const char *script =
		"cl=$(tr '\\0' '|' < /proc/$$/cmdline); "
		"case \"$cl\" in *'#end|') ;; *) exit 8;; esac; "
		"case \"$cl\" in *'||') exit 9;; esac; "
		"exit 42 #end";
	const char *args[] = { "--exec-via-handler", "/bin/sh", "-c",
	                       script, NULL };
	test_int_eq(run(args), 42);
}

test(exec_via_handler_environ_region_matches_guest_env)
{
	/* /proc/<pid>/environ is the kernel env region, rebuilt by each
	 * real exec from the execveat's envp. commit() must forward the
	 * guest envp there (pointers into the mapped exec_state) or every
	 * guest process shows an EMPTY environ — to itself and to `ps e`.
	 * The wrapper injects a marker into testhost's environment;
	 * perform() forwards testhost's envp as the guest envp, so the
	 * guest sh must find the marker in its own /proc/$$/environ. */
	static char script[512];
	snprintf(script, sizeof script,
	         "TAWC_E2E_ENVIRON=visible exec '%s' --exec-via-handler "
	         "/bin/sh -c 'tr \"\\\\0\" \"\\\\n\" < /proc/$$/environ | "
	         "grep -qx TAWC_E2E_ENVIRON=visible && exit 42; exit 8'",
	         TAWCROOT_TESTHOST_BIN);
	test_int_eq(run_sh(script), 42);
}

test(exec_via_handler_shebang_cmdline_has_interpreter)
{
	/* Shebang fidelity: like the kernel's binfmt_script, cmdline shows
	 * [interp, script-path, ...] and comm is the SCRIPT's basename
	 * (truncated to 15 chars, TASK_COMM_LEN), not the interpreter's.
	 * The exec handler reserves arg-region space for the interpreter
	 * prepend via cmdline_bytes (classify_loadable's shebang accounting). */
	const char *p = make_exec_file("title",
		"#!/bin/sh\n"
		"[ \"$(cat /proc/$$/comm)\" = tawcroot-classi ] || exit 7\n"
		"case \"$(tr '\\0' ' ' < /proc/$$/cmdline)\" in\n"
		"\"/bin/sh \"*\"tawcroot-classify-title\"*) exit 42;;\n"
		"*) exit 8;;\n"
		"esac\n");
	test_true(p != NULL);
	const char *args[] = { "--exec-via-handler", p, NULL };
	test_int_eq(run(args), 42);
	(void)unlink(p);
}

test(exec_via_handler_shebang_300_args_roundtrip)
{
	/* A #! script with a few hundred args: the loader's argv once
	 * had a fixed cap, so `./argc.sh` with 300 args exited 75. */
	const char *p = make_exec_file("argc300",
	                               "#!/bin/sh\n"
	                               "[ \"$#\" = 300 ] && exit 42\n"
	                               "exit 8\n");
	test_true(p != NULL);
	enum { N = 300 };
	static const char *args[N + 3];
	int n = 0;
	args[n++] = "--exec-via-handler";
	args[n++] = p;
	for (int i = 0; i < N; i++) args[n++] = "a";
	args[n] = NULL;
	test_int_eq(run(args), 42);
	(void)unlink(p);
}

test(exec_via_handler_100k_args_roundtrip)
{
	/* No tawcroot-side argc cap: the old 4096-entry exec_state limit
	 * is gone, so anything the kernel let reach us must survive the
	 * dance (test_exec_limits.c covers the kernel-exact edges). */
	enum { NA = 100000 };
	static char script[48];
	snprintf(script, sizeof script,
	         "[ \"$#\" = %d ] && exit 42; exit 8", (int)NA);
	static const char *args[NA + 6];
	int n = 0;
	args[n++] = "--exec-via-handler";
	args[n++] = "/bin/sh";
	args[n++] = "-c";
	args[n++] = script;
	args[n++] = "sh";
	for (int i = 0; i < NA; i++) args[n++] = "a";
	args[n] = NULL;
	test_int_eq(run(args), 42);
}
