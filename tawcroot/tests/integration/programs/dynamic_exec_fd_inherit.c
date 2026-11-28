/* While the main thread runs execs that fail late (a big argv, then a
 * file that is not an ELF), a sibling thread forks over and over; each
 * fork child checks none of the exec's internal fds it inherited would
 * survive its own exec (all are CLOEXEC).
 *
 * Exits 42 when no child saw one, 9 when one did. argv[1] is a
 * writable directory. */

#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int g_stop;

static int child_check(void)
{
	char p[64], l[256];
	for (int fd = 3; fd < 64; fd++) {
		snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
		ssize_t n = readlink(p, l, sizeof l - 1);
		if (n <= 0) continue;
		l[n] = 0;
		/* fork copies every fd; what must not happen is one that
		 * would survive the child's own exec. */
		if ((strstr(l, "tawcroot-exec-state") || strstr(l, "notelf")) &&
		    !(fcntl(fd, F_GETFD) & FD_CLOEXEC))
			return 1;
	}
	return 0;
}

static void *forker(void *arg)
{
	int *leaks = arg;
	while (!g_stop) {
		pid_t pid = fork();
		if (pid == 0) _exit(child_check());
		int st;
		if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
		    WEXITSTATUS(st) == 1)
			(*leaks)++;
	}
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc < 2) return 2;
	char path[4096];
	snprintf(path, sizeof path, "%s/notelf", argv[1]);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0 || write(fd, "\177ELFjunk", 8) != 8) return 3;
	close(fd);

	enum { N = 16, LEN = 64 * 1024 };
	char *big = malloc(LEN);
	if (!big) return 4;
	memset(big, 'a', LEN - 1);
	big[LEN - 1] = 0;
	char *eargv[N + 1];
	for (int i = 0; i < N; i++) eargv[i] = big;
	eargv[N] = NULL;
	char *eenv[] = { NULL };

	int leaks = 0;
	pthread_t t;
	if (pthread_create(&t, NULL, forker, &leaks) != 0) return 5;
	for (int i = 0; i < 300; i++) {
		if (syscall(SYS_execve, path, eargv, eenv) != -1) return 6;
	}
	g_stop = 1;
	pthread_join(t, NULL);
	if (leaks) {
		fprintf(stderr, "%d fork children inherited exec fds\n", leaks);
		return 9;
	}
	return 42;
}
