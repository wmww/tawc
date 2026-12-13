/* Guardrail for notes/tawcroot/sigsys-handler.md "Blocking calls": the
 * handler never waits on another process, peer or device. Every raw
 * syscall in src/ that can wait is listed here with its count per file
 * and why it is bounded (or which handoff/fallback it is). A new one
 * fails this test until it is either moved to guest context (rewind or
 * handoff, resume.h) or added here with its reason. */

#include <cleat/test.h>

#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef TAWCROOT_SRC_DIR
# define TAWCROOT_SRC_DIR ""
#endif

static const char *const BLOCKING[] = {
	"accept4", "accept", "connect", "sendto", "sendmsg", "recvfrom",
	"recvmsg", "ppoll", "pselect6", "epoll_pwait2", "epoll_pwait",
	"rt_sigsuspend", "nanosleep", "clock_nanosleep", "wait4", "waitid",
	"futex", "readv", "read", "writev", "write", "fcntl", "ioctl",
	"flock", "msgrcv", "msgsnd", "semop", "semtimedop",
};

static const struct {
	const char *file, *nr;
	int count;
	const char *why;
} ALLOWED[] = {
	{ "handler.c", "write", 1, "TAWCROOT_TRACE line to stderr" },
	/* The broker is its own process, never a handler. */
	{ "ipc_broker.c", "accept4", 1, "broker" },
	{ "ipc_broker.c", "epoll_pwait", 1, "broker" },
	{ "ipc_broker.c", "recvmsg", 1, "broker" },
	{ "ipc_broker.c", "sendmsg", 1, "broker" },
	{ "ipc_client.c", "connect", 2, "abstract socket, listening" },
	{ "ipc_client.c", "futex", 2, "client lock, held for one round trip" },
	{ "ipc_client.c", "recvmsg", 1, "broker reply: answered at once" },
	{ "ipc_client.c", "sendmsg", 1, "broker request" },
	{ "ipc_client.c", "wait4", 1, "spawn's middle child, exits at once" },
	{ "linkstore.c", "fcntl", 1, "store lock, held by peers' handlers" },
	{ "linkstore.c", "futex", 3, "store mutex, held for one operation" },
	{ "rtnl_emu.c", "connect", 1, "internal abstract socket" },
	{ "rtnl_emu.c", "ioctl", 3, "SIOCGIF* on an inet socket" },
	{ "rtnl_emu.c", "recvfrom", 1, "kernel netlink reply" },
	{ "rtnl_emu.c", "sendto", 2, "MSG_DONTWAIT / kernel netlink" },
	{ "shm.c", "nanosleep", 1, "1 ms retries while another process "
				   "swaps a migrated segment's fds (its "
				   "handler's critical section)" },
	{ "shm.c", "futex", 2, "this process's open lock: one open, or the "
			       "copy of one segment it migrates" },
	{ "syscalls_fd.c", "fcntl", 2, "non-lock cmds; lock waits are "
				       "handoffs" },
	{ "syscalls_ioctl.c", "ioctl", 5, "gets, netdev; termios2 sets are "
					  "handoffs, here only as fallback" },
	{ "syscalls_ipc.c", "futex", 2, "shm attach table lock" },
	{ "syscalls_legacy_x86.c", "epoll_pwait", 1, "zero timeout" },
	{ "syscalls_legacy_x86.c", "ppoll", 1, "zero timeout" },
	{ "syscalls_legacy_x86.c", "pselect6", 1, "zero timeout" },
	{ "syscalls_socket.c", "futex", 2, "sock_parents writers' lock" },
	{ "syscalls_socket.c", "sendmsg", 3, "non-blocking; blocking ones are "
					     "handoffs" },
	{ "syscalls_socket.c", "sendto", 3, "non-blocking; blocking ones are "
					    "handoffs" },
	{ "syscalls_stat.c", "read", 1, "a /proc file" },
};

#define N_ALLOWED (sizeof ALLOWED / sizeof ALLOWED[0])
#define N_BLOCKING (sizeof BLOCKING / sizeof BLOCKING[0])

static int count_in(const char *text, const char *nr)
{
	char re_s[128];
	snprintf(re_s, sizeof re_s,
		 "TAWC_RAW\\([[:space:]]*TAWC_SYS_%s[^a-z0-9_]", nr);
	regex_t re;
	if (regcomp(&re, re_s, REG_EXTENDED)) return -1;
	int n = 0;
	regmatch_t m;
	for (const char *p = text; !regexec(&re, p, 1, &m, 0); p += m.rm_eo)
		n++;
	regfree(&re);
	return n;
}

static char *slurp(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *b = malloc((size_t)n + 1);
	if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
	if (b) b[n] = 0;
	fclose(f);
	return b;
}

test(no_unlisted_blocking_raw_syscalls)
{
#if defined(__ANDROID__)
	printf("    skipping (sources are host-only)\n");
	return;
#else
	char cmd[512];
	snprintf(cmd, sizeof cmd, "ls %s/*.c", TAWCROOT_SRC_DIR);
	FILE *ls = popen(cmd, "r");
	test_nonnull(ls);
	char path[512];
	int files = 0;
	while (fgets(path, sizeof path, ls)) {
		path[strcspn(path, "\n")] = 0;
		char *text = slurp(path);
		test_nonnull(text);
		if (!text) continue;
		files++;
		const char *base = strrchr(path, '/') + 1;
		for (size_t i = 0; i < N_BLOCKING; i++) {
			int want = 0;
			for (size_t j = 0; j < N_ALLOWED; j++)
				if (!strcmp(ALLOWED[j].file, base) &&
				    !strcmp(ALLOWED[j].nr, BLOCKING[i]))
					want = ALLOWED[j].count;
			int got = count_in(text, BLOCKING[i]);
			if (got != want)
				printf("    %s: %d raw %s (audited: %d)\n", base,
				       got, BLOCKING[i], want);
			test_int_eq(got, want);
		}
		free(text);
	}
	pclose(ls);
	test_true(files > 30);
#endif
}
