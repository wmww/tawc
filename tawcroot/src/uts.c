/* uname(2) with the guest's hostname. See include/uts.h. */

#include <stddef.h>
#include <stdint.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "path.h"
#include "raw_sys.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "usercopy.h"
#include "uts.h"

/* Linux's new_utsname. */
enum { UTS_NODENAME = 1, UTS_FIELDS = 6 };
struct uts { char f[UTS_FIELDS][TAWC_UTS_FIELD]; };

static int is_blank(char c)
{ return c == ' ' || c == '\t' || c == '\r'; }

static int is_name_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_';
}

size_t tawcroot_hostname_parse(const char *text, size_t n,
			       char out[TAWC_UTS_FIELD])
{
	size_t i = 0;
	while (i < n) {
		size_t s = i;
		while (i < n && text[i] != '\n') i++;
		size_t e = i++;
		while (s < e && is_blank(text[s])) s++;
		while (e > s && is_blank(text[e - 1])) e--;
		if (s == e || text[s] == '#') continue;
		if (e - s >= TAWC_UTS_FIELD) return 0;
		for (size_t k = s; k < e; k++)
			if (!is_name_char(text[k])) return 0;
		memcpy(out, text + s, e - s);
		out[e - s] = 0;
		return e - s;
	}
	return 0;
}

/* Guest hostname from /etc/hostname; 0 when it names none. */
static size_t hostname_from_file(char out[TAWC_UTS_FIELD])
{
	long fd = tawcroot_open_in_view("/etc/hostname");
	if (fd < 0) return 0;
	char buf[512];
	long n = tawc_read((int)fd, buf, sizeof buf);
	tawc_close((int)fd);
	return n > 0 ? tawcroot_hostname_parse(buf, (size_t)n, out) : 0;
}

static long guest_uname(struct uts *u)
{
	memset(u, 0, sizeof *u);
	long r = TAWC_RAW(TAWC_SYS_uname, (long)u, 0, 0, 0, 0, 0);
	if (r < 0) return r;
	char name[TAWC_UTS_FIELD];
	size_t n = hostname_from_file(name);
	if (n) {
		memset(u->f[UTS_NODENAME], 0, TAWC_UTS_FIELD);
		memcpy(u->f[UTS_NODENAME], name, n);
	}
	return 0;
}

long tawcroot_hostname_get(char out[TAWC_UTS_FIELD])
{
	struct uts u;
	long r = guest_uname(&u);
	if (r < 0) return r;
	memcpy(out, u.f[UTS_NODENAME], TAWC_UTS_FIELD);
	out[TAWC_UTS_FIELD - 1] = 0;
	return 0;
}

static long handle_uname(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	struct uts u;
	long r = guest_uname(&u);
	if (r < 0) return r;
	return tawc_copy_to_guest((void *)(uintptr_t)args->a, &u, sizeof u);
}

void tawcroot_uts_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_uname, handle_uname);
}
