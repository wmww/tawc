/* getdents64 buffer filters; see include/dirent_filter.h. Pure: no
 * syscalls, no globals. */

#include <stddef.h>

#include "dirent_filter.h"
#include "tawc_string.h"

#define DIRENT64_RECLEN_OFF  16
#define DIRENT64_TYPE_OFF    18
#define DIRENT64_NAME_OFF    19

#define TAWC_DT_UNKNOWN 0
#define TAWC_DT_LNK     10

/* Skip "<digits>" at link[*i]; 0 if there are none. */
static int skip_digits(const char *link, long n, long *i)
{
	long start = *i;
	while (*i < n && link[*i] >= '0' && link[*i] <= '9') (*i)++;
	return *i > start;
}

int tawcroot_dirent_filter_is_proc_fd_link(const char *link, long n)
{
	long i = 6;
	if (n < 10 || memcmp(link, "/proc/", 6) != 0 ||
	    !skip_digits(link, n, &i))
		return 0;
	if (n - i > 6 && memcmp(link + i, "/task/", 6) == 0) {
		i += 6;
		if (!skip_digits(link, n, &i)) return 0;
	}
	return n - i == 3 && memcmp(link + i, "/fd", 3) == 0;
}

int tawcroot_dirent_filter_dname_to_fd(const char *name, int *out)
{
	if (!name || !out) return 0;
	/* Accumulate in unsigned long so a long numeric d_name can't
	 * trigger signed-overflow UB during the *10 multiply (the .o
	 * for the post-multiply check is allowed to elide it under
	 * -O2). Cap before any int comparison. */
	unsigned long v = 0;
	const char *p = name;
	if (*p == 0) return 0;
	while (*p) {
		if (*p < '0' || *p > '9') return 0;
		v = v * 10 + (unsigned long)(*p - '0');
		/* fds are int — anything past INT_MAX cannot be one. */
		if (v > 0x7fffffffUL) return 0;
		p++;
	}
	*out = (int)v;
	return 1;
}

int tawcroot_dirent_filter_dname_is_reserved(const char *name,
					     const int *reserved_fds,
					     size_t n_reserved)
{
	if (!reserved_fds || n_reserved == 0) return 0;
	int v;
	if (!tawcroot_dirent_filter_dname_to_fd(name, &v)) return 0;
	for (size_t i = 0; i < n_reserved; i++) {
		if (reserved_fds[i] == v) return 1;
	}
	return 0;
}

long tawcroot_dirent_filter_compact(void *buf, long n,
				    const int *reserved_fds,
				    size_t n_reserved)
{
	if (!buf || n <= 0 || !reserved_fds || n_reserved == 0) return n;
	unsigned char *p = (unsigned char *)buf;
	long out = 0;
	long in = 0;
	while (in < n) {
		unsigned short reclen;
		__builtin_memcpy(&reclen, p + in + DIRENT64_RECLEN_OFF, 2);
		/* A record needs at least the fixed header plus a NUL name
		 * byte; anything smaller (zero included) is malformed and
		 * would put `name` outside the record. */
		if (reclen < DIRENT64_NAME_OFF + 1 || in + (long)reclen > n)
			goto malformed;
		const char *name = (const char *)(p + in + DIRENT64_NAME_OFF);
		/* The buffer is guest memory — another guest thread can race
		 * the kernel's writes. Require the name's NUL inside the
		 * record so the digit scan below can't walk out of bounds. */
		int has_nul = 0;
		for (long k = DIRENT64_NAME_OFF; k < (long)reclen; k++) {
			if (p[in + k] == 0) { has_nul = 1; break; }
		}
		if (!has_nul)
			goto malformed;
		if (!tawcroot_dirent_filter_dname_is_reserved(
		        name, reserved_fds, n_reserved)) {
			if (out != in)
				__builtin_memmove(p + out, p + in, reclen);
			out += reclen;
		}
		in += reclen;
	}
	return out;

malformed:
	/* If nothing was dropped yet the buffer is byte-identical to the
	 * kernel's output — hand it back unfiltered. Once entries have
	 * been compacted away, [out, in) is stale bytes mid-record, so
	 * returning the original length would hand the guest a corrupted
	 * stream; drop the malformed tail instead. */
	return out == in ? n : out;
}

int tawcroot_dirent_filter_may_filter(const void *buf, long n)
{
	if (!buf || n <= 0) return 0;
	const unsigned char *p = (const unsigned char *)buf;
	long in = 0;
	while (in < n) {
		unsigned short reclen;
		__builtin_memcpy(&reclen, p + in + DIRENT64_RECLEN_OFF, 2);
		if (reclen < DIRENT64_NAME_OFF + 1 || in + (long)reclen > n)
			return 1;
		unsigned char t = p[in + DIRENT64_TYPE_OFF];
		if (t == TAWC_DT_LNK || t == TAWC_DT_UNKNOWN) return 1;
		in += reclen;
	}
	return 0;
}

long tawcroot_dirent_filter_delink_types(void *buf, long n)
{
	if (!buf || n <= 0) return n;
	unsigned char *p = (unsigned char *)buf;
	long in = 0;
	while (in < n) {
		unsigned short reclen;
		__builtin_memcpy(&reclen, p + in + DIRENT64_RECLEN_OFF, 2);
		/* Guest memory: bail on a malformed record. Flips already
		 * made stay (they're valid records); the tail is left
		 * exactly as the kernel wrote it. */
		if (reclen < DIRENT64_NAME_OFF + 1 || in + (long)reclen > n)
			break;
		if (p[in + DIRENT64_TYPE_OFF] == TAWC_DT_LNK)
			p[in + DIRENT64_TYPE_OFF] = TAWC_DT_UNKNOWN;
		in += reclen;
	}
	return n;
}

long tawcroot_dirent_filter_repack_legacy(void *buf, long n)
{
	if (!buf || n <= 0) return n;
	unsigned char *p = (unsigned char *)buf;
	long in = 0;
	while (in < n) {
		unsigned short reclen;
		__builtin_memcpy(&reclen, p + in + DIRENT64_RECLEN_OFF, 2);
		/* Guest memory: bail on a malformed record. Converted
		 * records are valid legacy dirents; the unconverted tail
		 * would misparse as legacy, so drop it. */
		if (reclen < DIRENT64_NAME_OFF + 1 || in + (long)reclen > n)
			return in;
		unsigned char d_type = p[in + DIRENT64_TYPE_OFF];
		/* Shift name+NUL+padding left one byte, then plant d_type
		 * in the last byte. The kernel's reclen (≥ 20+namelen for
		 * the 64 layout) guarantees the name's NUL lands at or
		 * before reclen-2, so the type byte never clobbers it. */
		__builtin_memmove(p + in + DIRENT64_TYPE_OFF,
		                  p + in + DIRENT64_NAME_OFF,
		                  (size_t)reclen - DIRENT64_NAME_OFF);
		p[in + reclen - 1] = d_type;
		in += reclen;
	}
	return n;
}
