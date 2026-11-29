/* Exec probe: runs a set of execve experiments (argv/envp limits,
 * state that survives exec) and prints one "name: outcome" line each.
 * The test runs it natively and under tawcroot and requires identical
 * output, so tawcroot is compared against the kernel, not against
 * constants baked into the test.
 *
 *   dynamic_exec_limits report <self-path> <tmpdir>
 *
 * Exec targets are this binary in a check mode (argv[1] after shebang
 * rewriting): "ok" exits 0; "count N" exits 0 iff argc == N; "cmdline"
 * exits 0 iff /proc/self/cmdline is exactly the NUL-joined argv;
 * "sigmask [sys]" exits 0 iff SIGUSR1+SIGCHLD (+SIGSYS) are blocked
 * and SIGUSR1 is pending; "arglen ..." (a shebang argument) prints its
 * length; "auxv" prints the host-forwarded auxv entries; "auxids"
 * exits 0 iff AT_UID.. match the dropped ids.
 *
 * Outcomes: "ok", "exit N", "signal N", or the execve errno name.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *self;
static char tmpdir[1024];
static size_t max_strlen;       /* MAX_ARG_STRLEN incl. NUL */
static sigset_t pre_block;      /* blocked (and SIGUSR1 raised) pre-exec */
static int pre_drop_ids;        /* drop to uid/gid 4321 pre-exec */
static const char *pre_chdir;   /* chdir here pre-exec */

static size_t budget(rlim_t stack)
{
	size_t lim = 6u << 20;
	if (stack / 4 < lim) lim = (size_t)(stack / 4);
	return lim < (128u << 10) ? (128u << 10) : lim;
}

static char *filled(size_t n, char c)
{
	char *s = malloc(n + 1);
	memset(s, c, n);
	s[n] = 0;
	return s;
}

static const char *errname(int e)
{
	static char buf[16];
	switch (e) {
	case E2BIG:        return "E2BIG";
	case ENOENT:       return "ENOENT";
	case ENAMETOOLONG: return "ENAMETOOLONG";
	case EFAULT:       return "EFAULT";
	case EACCES:       return "EACCES";
	case ENOEXEC:      return "ENOEXEC";
	case ENOMEM:       return "ENOMEM";
	case ELOOP:        return "ELOOP";
	case EBADF:        return "EBADF";
	}
	snprintf(buf, sizeof buf, "errno %d", e);
	return buf;
}

static long vm_size(void)
{
	long vm = 0;
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "VmSize: %ld", &vm) == 1) break;
	if (f) fclose(f);
	return vm * 1024;
}

/* `as` sentinel: glycin's sandbox limit (glycin-core/src/sandbox.rs
 * set_memory_limit) in a child whose address space is already past
 * it, like a big GTK app's: 80% of min(MemAvailable + SwapFree,
 * 20 GiB) - 200 MiB. */
#define AS_GLYCIN ((rlim_t)1)

static rlim_t glycin_as(void)
{
	unsigned long long kb = 0, v;
	int seen = 0;
	FILE *f = fopen("/proc/meminfo", "r");
	char line[256];
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "MemAvailable: %llu", &v) == 1 ||
		    sscanf(line, "SwapFree: %llu", &v) == 1) {
			kb += v;
			seen = 1;
		}
	if (f) fclose(f);
	unsigned long long avail = seen ? kb * 1024 : 1ULL << 30;
	if (avail > 20ULL << 30) avail = 20ULL << 30;
	avail = avail > 200ULL << 20 ? avail - (200ULL << 20) : 0;
	rlim_t lim = (rlim_t)((double)avail * 0.8);
	long vm = vm_size();
	if ((rlim_t)vm < lim + (64u << 20))
		mmap(NULL, lim + (64u << 20) - (rlim_t)vm, PROT_NONE,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return lim;
}

/* Touch `left` bytes of stack, page by page from the top down. */
__attribute__((noinline)) static int burn_stack(size_t left)
{
	volatile char b[65536];
	for (long i = sizeof b - 1; i >= 0; i -= 4096) b[i] = 1;
	if (left <= sizeof b) return b[0];
	return burn_stack(left - sizeof b) + b[4096] - 1;
}

/* Fork, optionally set RLIMIT_STACK / RLIMIT_AS, execve, and describe
 * the result. */
static void try_exec(const char *name, const char *path, char **argv,
                     char **envp, rlim_t stack, rlim_t as)
{
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) != 0) { perror("pipe"); exit(1); }
	pid_t pid = fork();
	if (pid == 0) {
		struct rlimit rl = { stack, stack };
		if (stack) setrlimit(RLIMIT_STACK, &rl);
		if (as == AS_GLYCIN) as = glycin_as();
		struct rlimit al = { as, as };
		if (as) setrlimit(RLIMIT_AS, &al);
		/* Only fake root can drop: natively this is skipped as "ok". */
		if (pre_drop_ids && (setresgid(4321, 4321, 4321) != 0 ||
		                     setresuid(4321, 4321, 4321) != 0))
			_exit(0);
		if (pre_chdir && chdir(pre_chdir) != 0) _exit(126);
		if (sigismember(&pre_block, SIGUSR1)) {
			sigprocmask(SIG_BLOCK, &pre_block, NULL);
			raise(SIGUSR1);
		}
		execve(path, argv, envp);
		int e = errno;
		(void)!write(pfd[1], &e, sizeof e);
		_exit(127);
	}
	close(pfd[1]);
	int e = 0;
	ssize_t n = read(pfd[0], &e, sizeof e);
	close(pfd[0]);
	int st;
	waitpid(pid, &st, 0);
	if (n == (ssize_t)sizeof e) printf("%s: %s\n", name, errname(e));
	else if (WIFSIGNALED(st)) printf("%s: signal %d\n", name, WTERMSIG(st));
	else if (WEXITSTATUS(st)) printf("%s: exit %d\n", name, WEXITSTATUS(st));
	else printf("%s: ok\n", name);
	fflush(stdout);
}

/* argv = { "x", mode, fillers... }, sized so pointers + strings (with
 * `path` and no env) land exactly `delta` bytes past the budget. */
static char **budget_argv(const char *path, const char *mode, size_t lim,
                          long delta)
{
	size_t base = strlen(path) + 1 + 2 + strlen(mode) + 1;
	for (size_t k = 1;; k++) {
		size_t ptrs = (2 + k) * sizeof(char *);
		long fill = (long)lim + delta - (long)ptrs - (long)base;
		if (fill < (long)k) { fprintf(stderr, "budget\n"); exit(1); }
		if ((size_t)fill > k * max_strlen) continue;
		char **v = calloc(k + 3, sizeof *v);
		v[0] = "x";
		v[1] = (char *)mode;
		size_t each = (size_t)fill / k, extra = (size_t)fill % k;
		for (size_t i = 0; i < k; i++)
			v[2 + i] = filled(each + (i < extra) - 1, 'f');
		return v;
	}
}

static char *write_file(const char *tag, const char *text)
{
	char *p = malloc(1200);
	snprintf(p, 1200, "%s/exec-limits-%d-%s", tmpdir, (int)getpid(), tag);
	FILE *f = fopen(p, "w");
	fputs(text, f);
	fclose(f);
	chmod(p, 0755);
	return p;
}

static char *write_script(const char *tag, const char *mode)
{
	char line[1200];
	snprintf(line, sizeof line, "#!%s %s\n", self, mode);
	return write_file(tag, line);
}

/* "#!" parsing and chain depth, as binfmt_script / exec_binprm do. */
static void shebang_cases(void)
{
	char *noenv[] = { NULL };
	char *plain[] = { "x", NULL };
	char line[1200];
	struct { const char *name, *text; } c[] = {
		{ "shebang_long_arg", NULL },
		{ "shebang_long_interp", NULL },
		{ "shebang_empty", "#!" },
		{ "shebang_blank_line", "#!  \n" },
	};
	snprintf(line, sizeof line, "#!%s arglen %0300d\n", self, 0);
	c[0].text = line;
	char interp[400];
	snprintf(interp, sizeof interp, "#!/%0300d\n", 0);
	c[1].text = interp;
	for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
		char *p = write_file(c[i].name, c[i].text);
		try_exec(c[i].name, p, plain, noenv, 8 << 20, 0);
		unlink(p);
	}

	/* s1 -> s2 -> ... -> sN -> self. */
	for (int n = 5; n <= 6; n++) {
		char *s[7];
		for (int k = n; k >= 1; k--) {
			char tag[16];
			snprintf(tag, sizeof tag, "chain%d", k);
			if (k == n) snprintf(line, sizeof line, "#!%s ok\n", self);
			else snprintf(line, sizeof line, "#!%s\n", s[k + 1]);
			s[k] = write_file(tag, line);
		}
		char name[32];
		snprintf(name, sizeof name, "shebang_depth_%d", n);
		try_exec(name, s[1], plain, noenv, 8 << 20, 0);
		for (int k = 1; k <= n; k++) unlink(s[k]);
	}
}

static void try_fexecve(const char *name, int fd)
{
	pid_t pid = fork();
	if (pid == 0) {
		char *v[] = { "x", "ok", NULL }, *e[] = { NULL };
		/* fexecve(3), without libc's /proc fallbacks. */
		syscall(SYS_execveat, fd, "", v, e, AT_EMPTY_PATH);
		_exit(100 + errno);
	}
	int st;
	waitpid(pid, &st, 0);
	if (WIFEXITED(st) && WEXITSTATUS(st) >= 100)
		printf("%s: %s\n", name, errname(WEXITSTATUS(st) - 100));
	else if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
		printf("%s: ok\n", name);
	else
		printf("%s: status %d\n", name, st);
	fflush(stdout);
	close(fd);
}

static int copy_self(int to)
{
	int from = open(self, O_RDONLY);
	char buf[65536];
	ssize_t n;
	while ((n = read(from, buf, sizeof buf)) > 0)
		if (write(to, buf, (size_t)n) != n) return -1;
	close(from);
	return 0;
}

static void fexecve_cases(void)
{
	int m = (int)syscall(SYS_memfd_create, "exec-limits", 0);
	copy_self(m);
	try_fexecve("fexecve_memfd", m);

	char p[1200];
	snprintf(p, sizeof p, "%s/exec-limits-%d-unlinked", tmpdir, (int)getpid());
	int f = open(p, O_RDWR | O_CREAT | O_TRUNC, 0755);
	copy_self(f);
	close(f);
	f = open(p, O_RDONLY);
	unlink(p);
	try_fexecve("fexecve_unlinked", f);

	try_fexecve("fexecve_bad_fd", 999);
}

static void report(void)
{
	char *noenv[] = { NULL };
	const rlim_t MiB = 1 << 20;

	/* One string at MAX_ARG_STRLEN (NUL included), and one past it. */
	char *a_ok[]  = { "x", "ok", filled(max_strlen - 1, 'a'), NULL };
	char *a_big[] = { "x", "ok", filled(max_strlen, 'a'), NULL };
	try_exec("arg_strlen_max", self, a_ok, noenv, 8 * MiB, 0);
	try_exec("arg_strlen_over", self, a_big, noenv, 8 * MiB, 0);
	char *e_ok[]  = { filled(max_strlen - 1, 'e'), NULL };
	char *e_big[] = { filled(max_strlen, 'e'), NULL };
	char *plain[] = { "x", "ok", NULL };
	try_exec("env_strlen_max", self, plain, e_ok, 8 * MiB, 0);
	try_exec("env_strlen_over", self, plain, e_big, 8 * MiB, 0);

	/* Total budget, at the default and a lowered RLIMIT_STACK. */
	rlim_t stacks[] = { 8 * MiB, 1 * MiB };
	for (int i = 0; i < 2; i++) {
		char name[64];
		size_t lim = budget(stacks[i]);
		snprintf(name, sizeof name, "budget_%dM_exact", (int)(stacks[i] / MiB));
		try_exec(name, self, budget_argv(self, "ok", lim, 0), noenv,
		         stacks[i], 0);
		snprintf(name, sizeof name, "budget_%dM_over", (int)(stacks[i] / MiB));
		try_exec(name, self, budget_argv(self, "ok", lim, 1), noenv,
		         stacks[i], 0);
	}

	/* A one-letter relative path at the exact budget: tawcroot's own
	 * re-exec (path /dev/fd/N, its protocol argv) must still fit. */
	char sdir[1200], slink[1300];
	snprintf(sdir, sizeof sdir, "%s/exec-limits-%d-short", tmpdir,
	         (int)getpid());
	snprintf(slink, sizeof slink, "%s/x", sdir);
	if (mkdir(sdir, 0755) != 0 || symlink(self, slink) != 0) {
		perror("short");
		exit(1);
	}
	pre_chdir = sdir;
	try_exec("budget_short_path_exact", "x",
	         budget_argv("x", "ok", budget(8 * MiB), 0), noenv, 8 * MiB, 0);
	pre_chdir = NULL;
	unlink(slink);
	rmdir(sdir);

	/* 100k short arguments. */
	enum { N = 100000 };
	char **many = calloc(N + 4, sizeof *many);
	many[0] = "x"; many[1] = "count"; many[2] = "100003";
	for (int i = 3; i < N + 3; i++) many[i] = "a";
	try_exec("args_100k", self, many, noenv, 8 * MiB, 0);

	/* /proc/self/cmdline is exact at 300 KB and ~2 MB, with and
	 * without a shebang in front. */
	size_t sizes[] = { 300 << 10, budget(8 * MiB) - 4096 };
	for (int i = 0; i < 2; i++) {
		char name[64];
		snprintf(name, sizeof name, "cmdline_%zuk", sizes[i] >> 10);
		try_exec(name, self, budget_argv(self, "cmdline", sizes[i], 0),
		         noenv, 8 * MiB, 0);
		char *script = write_script("cmdline", "cmdline");
		char **v = budget_argv(script, "y", sizes[i], 0);
		snprintf(name, sizeof name, "cmdline_shebang_%zuk", sizes[i] >> 10);
		try_exec(name, script, v, noenv, 8 * MiB, 0);
		unlink(script);
	}

	/* Fits as given, but not after the shebang rewrite. */
	char *script = write_script("near", "ok");
	try_exec("shebang_over_budget", script,
	         budget_argv(script, "y", budget(8 * MiB), 0), noenv, 8 * MiB, 0);
	unlink(script);

	/* Lookup errors come before E2BIG. */
	try_exec("missing_over_budget", "/nonexistent/exec-limits",
	         a_big, noenv, 8 * MiB, 0);

	/* Path length: PATH_MAX - 1 chars reaches the lookup, PATH_MAX is
	 * ENAMETOOLONG. */
	char *p_ok = filled(4095, '/'), *p_big = filled(4096, '/');
	memcpy(p_ok + 4095 - 4, "nope", 4);
	try_exec("path_4095", p_ok, plain, noenv, 8 * MiB, 0);
	try_exec("path_4096", p_big, plain, noenv, 8 * MiB, 0);
	try_exec("exec_dir", "/", plain, noenv, 8 * MiB, 0);

	/* Bad pointers. */
	char *bad[] = { "x", (char *)8, NULL };
	try_exec("argv_bad_ptr", self, bad, noenv, 8 * MiB, 0);
	try_exec("argv_bad_array", self, (char **)8, noenv, 8 * MiB, 0);

	/* A small exec still works under a tight address-space limit. */
	try_exec("small_exec_tight_as", self, plain, noenv, 8 * MiB,
	         (rlim_t)vm_size() + 48 * MiB);
	/* And under one already below the caller's size (native exec
	 * needs no room in the old mm): glycin's, before it spawns bwrap. */
	/* tawcroot's own image and the guest stack fit a small one. */
	try_exec("exec_as_16m", self, plain, noenv, 8 * MiB, 16 * MiB);
	try_exec("glycin_as", self, plain, noenv, 8 * MiB, AS_GLYCIN);
	char *gcmd[] = { "x", "cmdline", filled(100000, 'g'),
	                 filled(100000, 'h'), filled(100000, 'i'), NULL };
	try_exec("glycin_as_cmdline", self, gcmd, e_ok, 8 * MiB, AS_GLYCIN);
	char *gsb = write_script("glycin-as", "ok");
	try_exec("glycin_as_shebang", gsb, plain, noenv, 8 * MiB, AS_GLYCIN);
	unlink(gsb);

	/* The main stack is as deep as RLIMIT_STACK says. */
	char *su48[] = { "x", "stackuse", "48", NULL };
	char *su4[] = { "x", "stackuse", "4", NULL };
	try_exec("stack_64m_use_48m", self, su48, noenv, 64 * MiB, 0);
	try_exec("stack_unlimited_use_48m", self, su48, noenv,
	         RLIM_INFINITY, 0);
	try_exec("stack_1m_use_4m", self, su4, noenv, 1 * MiB, 0);
	try_exec("stack_8m_use_4m", self, su4, noenv, 8 * MiB, 0);

	/* The blocked mask and pending signals survive execve. */
	sigemptyset(&pre_block);
	sigaddset(&pre_block, SIGUSR1);
	sigaddset(&pre_block, SIGCHLD);
	char *sm[] = { "x", "sigmask", NULL };
	try_exec("sigmask_kept", self, sm, noenv, 8 * MiB, 0);
	sigaddset(&pre_block, SIGSYS);
	char *sms[] = { "x", "sigmask", "sys", NULL };
	try_exec("sigmask_sigsys_kept", self, sms, noenv, 8 * MiB, 0);
	sigemptyset(&pre_block);

	shebang_cases();

	/* fexecve of files with no path: a memfd, an unlinked copy. */
	fexecve_cases();

	/* The guest auxv carries the host's entries and the virtual ids. */
	char *ax[] = { "x", "auxv", NULL };
	try_exec("auxv", self, ax, noenv, 8 * MiB, 0);
	char *ids[] = { "x", "auxids", NULL };
	pre_drop_ids = 1;
	try_exec("auxv_ids_after_drop", self, ids, noenv, 8 * MiB, 0);
	pre_drop_ids = 0;
}

static int print_auxv(void)
{
	static const struct { const char *name; unsigned long t; } a[] = {
		{ "HWCAP", AT_HWCAP }, { "HWCAP2", AT_HWCAP2 },
		{ "HWCAP3", 29 }, { "HWCAP4", 30 },
		{ "PAGESZ", AT_PAGESZ }, { "CLKTCK", AT_CLKTCK },
		{ "FLAGS", AT_FLAGS }, { "SECURE", AT_SECURE },
		{ "MINSIGSTKSZ", 51 }, { "RSEQ_FEATURE_SIZE", 27 },
		{ "RSEQ_ALIGN", 28 },
	};
	for (size_t i = 0; i < sizeof a / sizeof a[0]; i++)
		printf("  %s=%#lx\n", a[i].name, getauxval(a[i].t));
	const char *plat = (const char *)getauxval(AT_PLATFORM);
	printf("  PLATFORM=%s vdso=%d\n", plat ? plat : "-",
	       getauxval(AT_SYSINFO_EHDR) != 0);
	return 0;
}

static int check_auxids(void)
{
	return getauxval(AT_UID) == getuid() && getauxval(AT_EUID) == geteuid() &&
	       getauxval(AT_GID) == getgid() && getauxval(AT_EGID) == getegid() &&
	       getuid() == 4321 && getegid() == 4321 ? 0 : 3;
}

static int check_sigmask(int argc, char **argv)
{
	int sys = argc > 2 && !strcmp(argv[2], "sys");
	sigset_t cur, pend;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	sigpending(&pend);
	if (!sigismember(&cur, SIGUSR1) || !sigismember(&cur, SIGCHLD)) return 3;
	if (sigismember(&cur, SIGSYS) != sys) return 4;
	if (sigismember(&cur, SIGTERM)) return 5;
	if (!sigismember(&pend, SIGUSR1)) return 6;
	/* The kernel's view too (/proc never shows the SIGSYS shadow). */
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	unsigned long long blk = 0;
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "SigBlk: %llx", &blk) == 1) break;
	if (f) fclose(f);
	unsigned long long want = 1ull << (SIGUSR1 - 1) | 1ull << (SIGCHLD - 1);
	return (blk & want) == want ? 0 : 7;
}

static int check_cmdline(int argc, char **argv)
{
	size_t want = 0;
	for (int i = 0; i < argc; i++) want += strlen(argv[i]) + 1;
	char *buf = malloc(want + 2);
	int fd = open("/proc/self/cmdline", O_RDONLY);
	size_t got = 0;
	for (;;) {
		ssize_t n = read(fd, buf + got, want + 2 - got);
		if (n <= 0) break;
		got += (size_t)n;
		if (got == want + 2) break;
	}
	close(fd);
	if (got != want) return 3;
	char *p = buf;
	for (int i = 0; i < argc; i++) {
		if (strcmp(p, argv[i]) != 0) return 4;
		p += strlen(p) + 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	max_strlen = 32 * (size_t)sysconf(_SC_PAGESIZE);
	if (argc < 2) return 2;
	if (!strcmp(argv[1], "ok")) return 0;
	if (!strcmp(argv[1], "stackuse") && argc == 3)
		return burn_stack((size_t)atol(argv[2]) << 20) ? 0 : 1;
	if (!strcmp(argv[1], "count"))
		return argc >= 3 && argc == atoi(argv[2]) ? 0 : 3;
	if (!strcmp(argv[1], "cmdline")) return check_cmdline(argc, argv);
	if (!strcmp(argv[1], "sigmask")) return check_sigmask(argc, argv);
	if (!strcmp(argv[1], "auxv")) return print_auxv();
	if (!strcmp(argv[1], "auxids")) return check_auxids();
	if (!strncmp(argv[1], "arglen ", 7)) {
		printf("  arglen %zu\n", strlen(argv[1]));
		return 0;
	}
	if (!strcmp(argv[1], "report") && argc == 4) {
		self = argv[2];
		snprintf(tmpdir, sizeof tmpdir, "%s", argv[3]);
		report();
		return 0;
	}
	return 2;
}
