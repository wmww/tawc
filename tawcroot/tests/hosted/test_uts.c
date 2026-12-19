/* Hosted tests for the guest hostname (uts.c): uname(2) and
 * /proc/sys/kernel/hostname follow /etc/hostname. */

#include <cleat/test.h>

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "hosted.h"

#include "errno_neg.h"
#include "sysnr.h"
#include "uts.h"

test(hostname_parse)
{
	char max[65], over[66];
	memset(max, 'a', 64);  max[64] = 0;
	memset(over, 'a', 65); over[65] = 0;
	const struct { const char *in, *want; } T[] = {
		{ "box\n", "box" },
		{ "box", "box" },
		{ "# comment\n\n \tbox.lan \r\nother\n", "box.lan" },
		{ "", "" },
		{ "\n\n", "" },
		{ "# only\n", "" },
		{ "two words\n", "" },
		{ "esc\033[0m\n", "" },
		{ max, max },
		{ over, "" },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		char out[TAWC_UTS_FIELD] = "";
		test_int_eq(tawcroot_hostname_parse(T[i].in, strlen(T[i].in), out),
			    strlen(T[i].want));
		test_str_eq(out, T[i].want);
	}
}

static void set_hostname_file(TestCtx *test_ctx, th_view *v, const char *text)
{
	char p[4200];
	snprintf(p, sizeof p, "%s/etc/hostname", v->root);
	unlink(p);
	if (!text) return;
	FILE *f = fopen(p, "w");
	test_nonnull(f);
	fputs(text, f);
	test_int_eq(fclose(f), 0);
}

/* Both surfaces report `want`; the other uname fields are the kernel's. */
static void expect_hostname(TestCtx *test_ctx, const char *want)
{
	struct utsname real, got;
	test_int_eq(uname(&real), 0);
	memset(&got, 0xff, sizeof got);
	test_int_eq(th_sys(TAWC_SYS_uname, &got, 0, 0, 0, 0, 0), 0);
	test_str_eq(got.nodename, want);
	test_str_eq(got.sysname, real.sysname);
	test_str_eq(got.release, real.release);
	test_str_eq(got.version, real.version);
	test_str_eq(got.machine, real.machine);

	long fd = th_sys(TAWC_SYS_openat, AT_FDCWD, "/proc/sys/kernel/hostname",
			 O_RDONLY, 0, 0, 0);
	test_true(fd >= 0);
	char buf[80] = {0}, line[80];
	test_true(read((int)fd, buf, sizeof buf - 1) > 0);
	test_int_eq(close((int)fd), 0);
	snprintf(line, sizeof line, "%s\n", want);
	test_str_eq(buf, line);
}

test(hosted_uname_follows_etc_hostname)
{
	th_view v;
	th_setup(&v, "uts");
	struct utsname real;
	test_int_eq(uname(&real), 0);

	set_hostname_file(test_ctx, &v, "oneplus-9-arch\n");
	expect_hostname(test_ctx, "oneplus-9-arch");
	/* Read live: an edit needs no restart. */
	set_hostname_file(test_ctx, &v, "box\n");
	expect_hostname(test_ctx, "box");

	/* Unusable: the kernel's name. */
	set_hostname_file(test_ctx, &v, "not a name\n");
	expect_hostname(test_ctx, real.nodename);
	set_hostname_file(test_ctx, &v, NULL);
	expect_hostname(test_ctx, real.nodename);
	/* A FIFO must not block the handler (Android denies the shell uid
	 * creating one). */
	char p[4200];
	snprintf(p, sizeof p, "%s/etc/hostname", v.root);
	if (mkfifo(p, 0644) == 0) expect_hostname(test_ctx, real.nodename);

	test_int_eq(th_sys(TAWC_SYS_uname, 0, 0, 0, 0, 0, 0), TAWC_EFAULT);
	th_teardown(&v);
}
