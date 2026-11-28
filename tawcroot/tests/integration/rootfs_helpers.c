/* See rootfs_helpers.h. */

#include "rootfs_helpers.h"

#include <cleat/subproc.h>
#include <stc/cstr.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
# define PATH_MAX 4096
#endif

static int rmrf_one(const char *p, const struct stat *st, int type,
		    struct FTW *ftw)
{
	(void)st; (void)ftw;
	(void)(type == FTW_DP ? rmdir(p) : unlink(p));
	return 0;
}

static int rmrf_unlock(const char *p, const struct stat *st, int type,
		       struct FTW *ftw)
{
	(void)ftw;
	if ((type == FTW_D || type == FTW_DNR) && (st->st_mode & 0700) != 0700)
		(void)chmod(p, (st->st_mode & 07777) | 0700);
	return 0;
}

/* In-process: fork+exec of sh and rm costs ~30 ms a call on Android,
 * and the kill matrices call this hundreds of times. The pre-order pass
 * makes dirs writable first: a dead run can leave a 0555 rootfs behind. */
void rh_rmrf(const char *path)
{
	(void)nftw(path, rmrf_unlock, 32, FTW_PHYS);
	(void)nftw(path, rmrf_one, 32, FTW_DEPTH | FTW_PHYS);
}

bool rh_mkdir_p(const char *path, mode_t mode)
{
	/* mkdir -p semantics: create missing parents too (the name always
	 * promised this; the old one-level mkdir made callers stack
	 * per-component calls). */
	char buf[PATH_MAX];
	size_t n = strlen(path);
	if (n == 0 || n >= sizeof buf) return false;
	memcpy(buf, path, n + 1);
	for (char *p = buf + 1; *p; p++) {
		if (*p != '/') continue;
		*p = 0;
		if (mkdir(buf, mode) != 0 && errno != EEXIST) return false;
		*p = '/';
	}
	return mkdir(buf, mode) == 0 || errno == EEXIST;
}

bool rh_copy_file(const char *src, const char *dst, mode_t mode)
{
	int s = open(src, O_RDONLY);
	if (s < 0) {
		fprintf(stderr,
		        "rh_copy_file: open src=\"%s\" failed: %s\n",
		        src, strerror(errno));
		return false;
	}
	int d = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (d < 0) {
		fprintf(stderr,
		        "rh_copy_file: open dst=\"%s\" failed: %s\n",
		        dst, strerror(errno));
		close(s);
		return false;
	}
	char buf[65536];
	for (;;) {
		ssize_t n = read(s, buf, sizeof buf);
		if (n == 0) break;
		if (n < 0) {
			fprintf(stderr,
			        "rh_copy_file: read src=\"%s\" failed: %s\n",
			        src, strerror(errno));
			close(s); close(d); return false;
		}
		ssize_t off = 0;
		while (off < n) {
			ssize_t w = write(d, buf + off, n - off);
			if (w <= 0) {
				fprintf(stderr,
				        "rh_copy_file: write dst=\"%s\" failed: %s\n",
				        dst, w < 0 ? strerror(errno) : "short write");
				close(s); close(d); return false;
			}
			off += w;
		}
	}
	close(s); close(d);
	(void)chmod(dst, mode);
	return true;
}

bool rh_write_text(const char *path, const char *contents)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return false;
	size_t n = strlen(contents);
	bool ok = (write(fd, contents, n) == (ssize_t)n);
	close(fd);
	return ok;
}

bool rh_build_rootfs(const char *root, const char *const *bins)
{
	char p[PATH_MAX];
	static const char *const dirs[] = { "bin", "etc", "run" };
	for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
		snprintf(p, sizeof p, "%s/%s", root, dirs[i]);
		if (!rh_mkdir_p(p, 0755)) return false;
	}
	for (; *bins; bins++) {
		const char *base = strrchr(*bins, '/');
		snprintf(p, sizeof p, "%s/bin/%s", root, base ? base + 1 : *bins);
		if (!rh_copy_file(*bins, p, 0755)) return false;
	}
	return true;
}

int rh_run(const char *bin, const char *const *args)
{
	VecStr cmd = c_init(vec_str, {bin});
	for (; *args; args++) vec_str_push(&cmd, *args);
	int rc = -1;
	FailableResult res = run_subproc((SubprocArgs){
		.vec_cmd = cmd, .exit_code = &rc
	});
	failable_result_drop(&res);
	return rc;
}

bool rh_make_marker_path(char *out, size_t cap, const char *tag)
{
#ifndef TAWCROOT_TEST_TMPDIR
# define TAWCROOT_TEST_TMPDIR "/tmp"
#endif
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	int n = snprintf(out, cap,
			 TAWCROOT_TEST_TMPDIR "/tawc-test-%s-%d-%ld%09ld",
			 tag, (int)getpid(), (long)ts.tv_sec, ts.tv_nsec);
	return n > 0 && (size_t)n < cap;
}

/* The host scratch base is per-checkout (see Makefile); nothing else
 * creates it. Priority 101 runs before cleat's registration
 * constructors, which build rootfs trees under it. */
__attribute__((constructor(101))) static void rh_make_tmpdir(void)
{
	(void)rh_mkdir_p(TAWCROOT_TEST_TMPDIR, 0755);
}

bool rh_poll_for_path(const char *path, int ticks)
{
	for (int i = 0; i < ticks; i++) {
		if (access(path, F_OK) == 0) return true;
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 50 * 1000000 };
		nanosleep(&ts, NULL);
	}
	return false;
}

int rh_count_dir_entries(const char *path)
{
	DIR *d = opendir(path);
	if (!d) return -1;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strcmp(e->d_name, ".") == 0 ||
		    strcmp(e->d_name, "..") == 0)
			continue;
		n++;
	}
	closedir(d);
	return n;
}

bool rh_unlink_by_suffix(const char *dir, const char *suffix)
{
	DIR *d = opendir(dir);
	if (!d) return false;
	size_t sn = strlen(suffix);
	bool removed = false;
	struct dirent *e;
	while ((e = readdir(d))) {
		size_t n = strlen(e->d_name);
		if (n < sn || strcmp(e->d_name + n - sn, suffix) != 0)
			continue;
		char p[PATH_MAX + 300];
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		if (unlink(p) == 0) removed = true;
	}
	closedir(d);
	return removed;
}
