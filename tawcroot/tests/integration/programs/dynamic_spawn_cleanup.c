/* Spawns hundreds of children the way posix_spawn and vfork do (a
 * CLONE_VM child that execs), then checks the parent's per-thread
 * tables did not fill up with the children's tids:
 *
 *   - the DAC-override rescue still works: mkdir in argv[1], a 0555
 *     directory, succeeds as fake root;
 *   - a new thread can still block SIGSYS and read it back.
 *
 * Exits 42 on success. `exit0` as argv[1] is the child. */

#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void *block_sigsys(void *arg)
{
	(void)arg;
	sigset_t s, old;
	sigemptyset(&s);
	sigaddset(&s, SIGSYS);
	pthread_sigmask(SIG_BLOCK, &s, NULL);
	pthread_sigmask(SIG_BLOCK, NULL, &old);
	return (void *)(long)sigismember(&old, SIGSYS);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "exit0")) return 0;
	if (argc < 2) return 2;

	/* posix_spawn children restore this mask before exec, so each one
	 * records SIGSYS as blocked under its own tid. */
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGSYS);
	sigprocmask(SIG_BLOCK, &s, NULL);

	char *cargv[] = { argv[0], "exit0", NULL };
	for (int i = 0; i < 400; i++) {
		pid_t pid;
		if (i % 4 == 3) {
			pid = vfork();
			if (pid == 0) {
				execve(argv[0], cargv, environ);
				_exit(127);
			}
		} else if (posix_spawn(&pid, argv[0], NULL, NULL, cargv,
				       environ) != 0) {
			return 3;
		}
		int st;
		if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
		    WEXITSTATUS(st) != 0) {
			fprintf(stderr, "DBG i=%d st=%x\n", i, st);
			return 4;
		}
	}
	sigprocmask(SIG_UNBLOCK, &s, NULL);

	char p[4096];
	snprintf(p, sizeof p, "%s/made", argv[1]);
	if (mkdir(p, 0755) != 0) return 5;

	pthread_t t;
	void *blocked = 0;
	if (pthread_create(&t, NULL, block_sigsys, NULL) != 0 ||
	    pthread_join(t, &blocked) != 0 || !blocked)
		return 6;
	return 42;
}
