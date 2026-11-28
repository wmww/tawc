/* Freestanding static guest fixtures (static_<name>.c): raw syscalls
 * and a _start that calls fixture(argc, argv, envp). No libc; built
 * -static -nostdlib by tawcroot/Makefile. One TU per fixture.
 *
 * Exit codes are each fixture's contract with its tests; keep them
 * clear of tawcroot's own loader codes (60..89). */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <asm/unistd.h>
#include <linux/fcntl.h>

int fixture(int argc, char **argv, char **envp);

#if defined(__x86_64__)
static inline long sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;
	long rv;
	__asm__ __volatile__("syscall" : "=a"(rv)
			     : "0"(n), "D"(a), "S"(b), "d"(c), "r"(r10),
			       "r"(r8), "r"(r9)
			     : "rcx", "r11", "memory");
	return rv;
}
__asm__(".text\n.globl _start\n_start:\n"
	"	xor %ebp, %ebp\n"
	"	mov %rsp, %rdi\n"
	"	and $-16, %rsp\n"
	"	call fixture_entry\n"
	"	hlt\n");
#elif defined(__aarch64__)
static inline long sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;
	__asm__ __volatile__("svc #0" : "+r"(x0)
			     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4),
			       "r"(x5)
			     : "memory");
	return x0;
}
__asm__(".text\n.globl _start\n_start:\n"
	"	mov x0, sp\n"
	"	bl fixture_entry\n"
	"	brk #0\n");
#else
# error "unsupported arch"
#endif

/* sys(nr, args...): missing args are 0. */
#define sys(...) SYS_(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0)
#define SYS_(n, a, b, c, d, e, f, ...) \
	sys6((long)(n), (long)(a), (long)(b), (long)(c), (long)(d), \
	     (long)(e), (long)(f))

static inline __attribute__((noreturn)) void fx_exit(int code)
{
	for (;;) sys(__NR_exit_group, code);
}

/* `base + min(-rv, 60)`: the errno-encoding exit most fixtures use. */
static inline __attribute__((noreturn)) void fx_exit_errno(int base, long rv)
{
	long e = -rv;
	fx_exit(base + (int)(e > 60 ? 60 : e));
}

/* x86_64 fixtures keep using the legacy open(2) NR, as the asm did:
 * the Android filter outer-traps it there. */
static inline long fx_open(const char *path, int flags, int mode)
{
#if defined(__NR_open)
	return sys(__NR_open, path, flags, mode);
#else
	return sys(__NR_openat, AT_FDCWD, path, flags, mode);
#endif
}

static inline int fx_streq(const char *a, const char *b)
{
	while (*a && *a == *b) a++, b++;
	return *a == *b;
}

/* Raw fork; the child returns 0. */
static inline long fx_fork(void)
{
	return sys(__NR_clone, 17 /* SIGCHLD */);
}

/* Wait for `pid` and return its exit code; 71 = wait4 failed,
 * 72 = died by signal (the fork fixtures' shared key). */
static inline int fx_wait(long pid)
{
	int status = 0;
	if (sys(__NR_wait4, pid, &status) < 0) return 71;
	if (status & 0x7f) return 72;
	return (status >> 8) & 0xff;
}

/* The compiler may emit these for struct init or copies; volatile so
 * the loops are not themselves turned into calls. */
void *memset(void *d, int c, size_t n)
{
	volatile unsigned char *p = d;
	while (n--) *p++ = (unsigned char)c;
	return d;
}
void *memcpy(void *d, const void *s, size_t n)
{
	volatile unsigned char *p = d;
	const unsigned char *q = s;
	while (n--) *p++ = *q++;
	return d;
}

__attribute__((used, noreturn)) void fixture_entry(long *sp)
{
	int argc = (int)sp[0];
	char **argv = (char **)(sp + 1);
	fx_exit(fixture(argc, argv, argv + argc + 1));
}
