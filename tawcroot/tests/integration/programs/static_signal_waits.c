/* Signals vs blocking waits (wmww/tawc#27 and its siblings). argv[1]
 * names a case; each runs the same way natively and under tawcroot.
 * Handlers make a trapped syscall (getuid), so one run with SIGSYS
 * blocked dies by SIGSYS.
 *
 * Exit: 42 pass (skips print and pass), 2 bad usage, 3..9 setup,
 * 10..19 child/helper, 20..29 masked-wait reproducer, 30..39 NULL and
 * bad masks, 40..49 F_SETLKW, 50..59 SIGTERM kills, 90..99 accept,
 * 100..139 mask-table overflow (10 per stage), 140..149 FIFO opens,
 * 150..159 blocking connect, 160..169 blocking sendto/sendmsg,
 * 170..179 x86_64 legacy waits, 180..189 termios2 sets, 190..199
 * fork-like clone, 200..209 F_SETLKW on a high fd. A 10 s watchdog
 * SIGKILLs a hung case.
 *
 * argv[2] is the lock file; argv[3] the rootfs root as this process
 * sees it ("" under tawcroot), holding the FIFO `fifo` (mode 0755) and
 * the socket names. */

#include "fixture.h"

#define SIGKILL_  9
#define SIGUSR1_  10
#define SIGALRM_  14
#define SIGTERM_  15
#define SIGCONT_  18
#define SIGSTOP_  19
#define SIGURG_   23
#define SIGPROF_  27
#define SIGWINCH_ 28
#define SIGSYS_   31
#define BIT(s)    (1ULL << ((s) - 1))
#define ALL       (~0ULL)

#define SA_RESTART_  0x10000000UL
#define SA_RESTORER_ 0x04000000UL
#define EINTR_  4
#define ENXIO_  6
#define EAGAIN_ 11
#define EACCES_ 13
#define EINVAL_ 22
#define ENOTTY_ 25
#define ENOSYS_ 38
#define O_NONBLOCK_ 04000
#define O_NOCTTY_   0400
#define MSG_DONTWAIT_ 0x40

#ifndef __NR_epoll_pwait2
# define __NR_epoll_pwait2 441
#endif

struct ksigaction {
	void (*handler)(int);
	unsigned long flags;
	void (*restorer)(void);
	uint64_t mask;
};
struct ts { long sec, nsec; };
struct pollfd_ { int fd; short events, revents; };
struct pack { const uint64_t *p; unsigned long n; };
struct flock_ { short type, whence; long start, len; int pid; };
struct sun_ { unsigned short family; char path[108]; };
struct tv_ { long sec, usec; };
struct iov_ { const void *base; unsigned long len; };
struct msghdr_ {
	void *name; int namelen; struct iov_ *iov; unsigned long iovlen;
	void *control; unsigned long controllen; int flags;
};

void fx_restorer(void);
#if defined(__x86_64__)
__asm__(".text\n.globl fx_restorer\nfx_restorer:\n"
	"	mov $15, %eax\n	syscall\n	hlt\n");
#else
__asm__(".text\n.globl fx_restorer\nfx_restorer:\n"
	"	mov x8, #139\n	svc #0\n	brk #0\n");
#endif

/* fx_clone_stack(flags, stack_top, fn): raw clone onto a new stack;
 * the child calls fn() there and exits with its return value. */
long fx_clone_stack(long flags, void *stack_top, int (*fn)(void));
#if defined(__x86_64__)
__asm__(".text\n.globl fx_clone_stack\nfx_clone_stack:\n"
	"	sub $16, %rsi\n	mov %rdx, (%rsi)\n"
	"	xor %edx, %edx\n	xor %r10d, %r10d\n	xor %r8d, %r8d\n"
	"	mov $56, %eax\n	syscall\n"
	"	test %rax, %rax\n	jnz 1f\n"
	"	mov (%rsp), %rax\n	and $-16, %rsp\n	call *%rax\n"
	"	mov %eax, %edi\n	mov $231, %eax\n	syscall\n	hlt\n"
	"1:	ret\n");
#else
__asm__(".text\n.globl fx_clone_stack\nfx_clone_stack:\n"
	"	sub x1, x1, #16\n	str x2, [x1]\n"
	"	mov x2, xzr\n	mov x3, xzr\n	mov x4, xzr\n"
	"	mov x8, #220\n	svc #0\n	cbnz x0, 1f\n"
	"	ldr x9, [sp]\n	blr x9\n"
	"	mov x8, #94\n	svc #0\n	brk #0\n"
	"1:	ret\n");
#endif

/* ---- small helpers ---- */

static unsigned long slen(const char *s)
{
	unsigned long n = 0;
	while (s[n]) n++;
	return n;
}

static void say(const char *s) { sys(__NR_write, 2, s, slen(s)); }

static void say_num(long v)
{
	char b[24];
	int i = 23;
	int neg = v < 0;
	unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
	b[i] = 0;
	do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u);
	if (neg) b[--i] = '-';
	say(b + i);
}

static void say_rv(const char *what, long rv)
{
	say("signal_waits: ");
	say(what);
	say(" rv=");
	say_num(rv);
	say("\n");
}

static void sleep_ms(long ms)
{
	struct ts t = { ms / 1000, (ms % 1000) * 1000000L };
	while (sys(__NR_nanosleep, &t, &t) == -EINTR_) {}
}

static volatile int g_hits;
static volatile long g_uid;

static void on_sig(int s)
{
	(void)s;
	g_uid = sys(__NR_getuid);
	g_hits++;
}

static long set_handler(int sig, void (*h)(int), unsigned long flags)
{
	struct ksigaction sa = { h, flags | SA_RESTORER_, fx_restorer, 0 };
	return sys(__NR_rt_sigaction, sig, &sa, 0, 8);
}

static long sigmask(int how, uint64_t set)
{
	return sys(__NR_rt_sigprocmask, how, &set, 0, 8);
}

static uint64_t cur_mask(void)
{
	uint64_t m = 0;
	sys(__NR_rt_sigprocmask, 0, 0, &m, 8);
	return m;
}

/* Child that sends `sig` to `target` after `ms`. */
static long signaller(long target, int sig, long ms)
{
	long pid = fx_fork();
	if (pid == 0) {
		sleep_ms(ms);
		sys(__NR_kill, target, sig);
		fx_exit(0);
	}
	return pid;
}

/* ---- masked-wait reproducer (#27) ---- */

enum { K_PPOLL, K_PSELECT6, K_EPOLL_PWAIT, K_EPOLL_PWAIT2,
       K_RT_SIGSUSPEND, K_IO_PGETEVENTS };

static int repro(int kind, uint64_t mask)
{
	static const char *const names[] = { "ppoll", "pselect6",
		"epoll_pwait", "epoll_pwait2", "rt_sigsuspend",
		"io_pgetevents" };
	if (set_handler(SIGUSR1_, on_sig, 0) < 0) return 3;
	if (sigmask(0 /* SIG_BLOCK */, BIT(SIGUSR1_)) < 0) return 4;
	long ep = -1;
	unsigned long ctx = 0;
	if (kind == K_EPOLL_PWAIT || kind == K_EPOLL_PWAIT2) {
		ep = sys(__NR_epoll_create1, 0);
		if (ep < 0) return 5;
	}
	if (kind == K_IO_PGETEVENTS) {
		long rv = sys(__NR_io_setup, 1, &ctx);
		if (rv == -ENOSYS_) {
			say("signal_waits: io_setup ENOSYS, skipping\n");
			return 42;
		}
		if (rv < 0) { say_rv("io_setup", rv); return 6; }
	}
	g_hits = 0;
	long me = sys(__NR_getpid);
	long child = signaller(me, SIGUSR1_, 50);
	if (child < 0) return 7;

	struct ts t = { 5, 0 };
	struct pack pk = { &mask, 8 };
	char ev[64];
	long rv;
	switch (kind) {
	case K_PPOLL:
		rv = sys(__NR_ppoll, 0, 0, &t, &mask, 8);
		break;
	case K_PSELECT6:
		rv = sys(__NR_pselect6, 0, 0, 0, 0, &t, &pk);
		break;
	case K_EPOLL_PWAIT:
		rv = sys(__NR_epoll_pwait, ep, ev, 1, 5000, &mask, 8);
		break;
	case K_EPOLL_PWAIT2:
		rv = sys(__NR_epoll_pwait2, ep, ev, 1, &t, &mask, 8);
		break;
	case K_RT_SIGSUSPEND:
		rv = sys(__NR_rt_sigsuspend, &mask, 8);
		break;
	default:
		rv = sys(__NR_io_pgetevents, ctx, 1, 1, ev, &t, &pk);
		break;
	}
	int crc = fx_wait(child);
	if (ctx) sys(__NR_io_destroy, ctx);
	if (ep >= 0) sys(__NR_close, ep);
	if (rv == -ENOSYS_ &&
	    (kind == K_EPOLL_PWAIT2 || kind == K_IO_PGETEVENTS)) {
		say("signal_waits: ");
		say(names[kind]);
		say(" ENOSYS, skipping\n");
		return 42;
	}
	if (rv != -EINTR_) { say_rv(names[kind], rv); return 20; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 21; }
	if (g_uid < 0) return 22;
	uint64_t m = cur_mask();
	if (!(m & BIT(SIGUSR1_)) || (m & BIT(SIGSYS_))) return 23;
	if (crc != 0) return 10;
	return 42;
}

/* ---- NULL and bad masks ---- */

static int null_mask(void)
{
	struct ts zero = { 0, 0 };
	char ev[64];
	long ep = sys(__NR_epoll_create1, 0);
	if (ep < 0) return 5;
	long rv;
	if ((rv = sys(__NR_ppoll, 0, 0, &zero, 0, 8)) != 0) {
		say_rv("ppoll NULL", rv); return 30;
	}
	if ((rv = sys(__NR_epoll_pwait, ep, ev, 1, 0, 0, 8)) != 0) {
		say_rv("epoll_pwait NULL", rv); return 31;
	}
	if ((rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, 0)) != 0) {
		say_rv("pselect6 NULL pack", rv); return 32;
	}
	struct pack np = { 0, 8 };
	if ((rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, &np)) != 0) {
		say_rv("pselect6 {NULL,8}", rv); return 33;
	}
	rv = sys(__NR_epoll_pwait2, ep, ev, 1, &zero, 0, 8);
	if (rv != 0 && rv != -ENOSYS_) {
		say_rv("epoll_pwait2 NULL", rv); return 34;
	}
	/* A ready fd still reports through a masked wait. */
	int p[2];
	if (sys(__NR_pipe2, p, 0) < 0) return 6;
	sys(__NR_write, p[1], "x", 1);
	uint64_t m = BIT(SIGSYS_);
	struct pollfd_ pf = { p[0], 1 /* POLLIN */, 0 };
	if ((rv = sys(__NR_ppoll, &pf, 1, &zero, &m, 8)) != 1 ||
	    pf.revents != 1) {
		say_rv("ppoll ready", rv); return 35;
	}
	pf.revents = 0;
	if ((rv = sys(__NR_ppoll, &pf, 1, &zero, 0, 8)) != 1 ||
	    pf.revents != 1) {
		say_rv("ppoll ready NULL", rv); return 36;
	}
	return 42;
}

static int mask_errors(void)
{
	struct ts zero = { 0, 0 };
	uint64_t m = BIT(SIGSYS_);
	long rv;
	if ((rv = sys(__NR_ppoll, 0, 0, &zero, 8, 8)) != -14 /* EFAULT */) {
		say_rv("ppoll bad mask", rv); return 37;
	}
	if ((rv = sys(__NR_ppoll, 0, 0, &zero, &m, 4)) != -22 /* EINVAL */) {
		say_rv("ppoll bad size", rv); return 38;
	}
	struct pack bp = { &m, 4 };
	if ((rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, &bp)) != -22) {
		say_rv("pselect6 bad size", rv); return 39;
	}
	return 42;
}

/* ---- mask table overflow: >127 distinct masks, then handoffs ---- */

static int mask_overflow(void)
{
	struct ts zero = { 0, 0 };
	for (uint64_t i = 1; i <= 140; i++) {
		uint64_t m = BIT(SIGSYS_) | (i << 34);
		long rv = sys(__NR_ppoll, 0, 0, &zero, &m, 8);
		if (rv != 0) { say_rv("overflow ppoll", rv); return 100; }
	}
	struct pack np = { 0, 8 };
	long rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, &np);
	if (rv != 0) { say_rv("overflow pselect6 {NULL,8}", rv); return 101; }
	static const struct { int kind; uint64_t extra; } st[] = {
		{ K_PPOLL, 0 },
		{ K_PSELECT6, BIT(SIGURG_) },
		{ K_EPOLL_PWAIT, BIT(SIGWINCH_) },
		{ K_RT_SIGSUSPEND, BIT(SIGPROF_) },
	};
	for (int s = 0; s < 4; s++) {
		int r = repro(st[s].kind, ALL & ~BIT(SIGUSR1_) & ~st[s].extra);
		if (r == 42) continue;
		say_rv("overflow stage", s);
		return r >= 20 && r < 30 ? 100 + 10 * (s + 1) + (r - 20) : r;
	}
	return 42;
}

/* ---- paths in the rootfs ---- */

static const char *g_dir = "";

static const char *rpath(int slot, const char *name)
{
	static char buf[4][200];
	char *b = buf[slot];
	unsigned long n = 0;
	for (const char *p = g_dir; *p && n < 150; p++) b[n++] = *p;
	b[n++] = '/';
	for (const char *p = name; *p && n < 199; p++) b[n++] = *p;
	b[n] = 0;
	return b;
}

static long set_addr(struct sun_ *a, const char *path, int abstract)
{
	a->family = 1;
	unsigned long n = slen(path);
	if (n + 2 > sizeof a->path) return -1;
	if (abstract) {
		a->path[0] = 0;
		for (unsigned long i = 0; i < n; i++) a->path[i + 1] = path[i];
		return 2 + 1 + n;
	}
	for (unsigned long i = 0; i <= n; i++) a->path[i] = path[i];
	return 2 + n + 1;
}

static long unlink_path(const char *p)
{
	return sys(__NR_unlinkat, AT_FDCWD, p, 0);
}


/* ---- FIFO opens (handed off: open of a FIFO with no peer) ---- */

static int fifo_eintr(void)
{
	if (set_handler(SIGUSR1_, on_sig, 0) < 0) return 3;
	g_hits = 0;
	long child = signaller(sys(__NR_getpid), SIGUSR1_, 50);
	if (child < 0) return 4;
	long rv = fx_open(rpath(0, "fifo"), O_RDONLY, 0);
	int crc = fx_wait(child);
	if (rv != -EINTR_) { say_rv("fifo open", rv); return 140; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 141; }
	return crc ? 10 : 42;
}

static int fifo_restart(void)
{
	if (set_handler(SIGUSR1_, on_sig, SA_RESTART_) < 0) return 3;
	g_hits = 0;
	long me = sys(__NR_getpid);
	long child = fx_fork();
	if (child == 0) {
		sleep_ms(50);
		sys(__NR_kill, me, SIGUSR1_);
		sleep_ms(100);
		long w = fx_open(rpath(0, "fifo"), O_WRONLY, 0);
		if (w < 0) fx_exit(13);
		if (sys(__NR_write, w, "x", 1) != 1) fx_exit(14);
		fx_exit(0);
	}
	if (child < 0) return 4;
	long rv = fx_open(rpath(0, "fifo"), O_RDONLY, 0);
	char b = 0;
	long n = rv >= 0 ? sys(__NR_read, rv, &b, 1) : -1;
	int crc = fx_wait(child);
	if (rv < 0) { say_rv("fifo open", rv); return 142; }
	if (n != 1 || b != 'x') { say_rv("fifo read", n); return 143; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 141; }
	return crc ? 10 + (crc & 7) : 42;
}

static int fifo_nonblock(void)
{
	const char *p = rpath(0, "fifo");
	long rv = fx_open(p, O_WRONLY | O_NONBLOCK_, 0);
	if (rv != -ENXIO_) { say_rv("fifo O_WRONLY|O_NONBLOCK", rv); return 144; }
	long r = fx_open(p, O_RDONLY | O_NONBLOCK_, 0);
	if (r < 0) { say_rv("fifo O_RDONLY|O_NONBLOCK", r); return 145; }
	/* With a reader, a nonblocking writer opens. */
	long w = fx_open(p, O_WRONLY | O_NONBLOCK_, 0);
	if (w < 0) { say_rv("fifo writer with reader", w); return 146; }
	return 42;
}

static int exec_fifo(void)
{
	const char *p = rpath(0, "fifo");
	const char *argv[] = { p, 0 };
	const char *envp[] = { 0 };
	long rv = sys(__NR_execve, p, argv, envp);
	if (rv != -EACCES_) { say_rv("execve fifo", rv); return 147; }
	return 42;
}

/* ---- blocking connect ---- */

/* A listener with backlog 0, its queue filled with nonblocking
 * connects (left open), at "sock" in the rootfs or an abstract name.
 * Those are shared machine-wide, so it carries our pid. */
static long full_listener(struct sun_ *addr, long *alen, int abstract)
{
	long l = sys(__NR_socket, 1, 1, 0);
	if (l < 0) return l;
	char name[] = "tawcroot-signal-waits-0000000000";
	long pid = sys(__NR_getpid);
	for (char *q = name + sizeof name - 2; pid; pid /= 10)
		*q-- = (char)('0' + pid % 10);
	const char *p = abstract ? name : rpath(1, "sock");
	if (!abstract) unlink_path(p);
	*alen = set_addr(addr, p, abstract);
	long rv = sys(__NR_bind, l, addr, *alen);
	if (rv < 0) { say_rv("bind", rv); return rv; }
	if ((rv = sys(__NR_listen, l, 0)) < 0) return rv;
	for (int i = 0; i < 64; i++) {
		long c = sys(__NR_socket, 1, 1 | O_NONBLOCK_, 0);
		if (c < 0) return c;
		rv = sys(__NR_connect, c, addr, *alen);
		if (rv == -EAGAIN_) { sys(__NR_close, c); return l; }
		if (rv < 0) { say_rv("fill connect", rv); return rv; }
	}
	return -1;
}

static int connect_case(int restart, int abstract)
{
	struct sun_ addr;
	long alen;
	long l = full_listener(&addr, &alen, abstract);
	if (l < 0) { say_rv("full listener", l); return 3; }
	if (set_handler(SIGUSR1_, on_sig, restart ? SA_RESTART_ : 0) < 0)
		return 4;
	g_hits = 0;
	long me = sys(__NR_getpid);
	long child = fx_fork();
	if (child == 0) {
		sleep_ms(50);
		sys(__NR_kill, me, SIGUSR1_);
		if (!restart) fx_exit(0);
		sleep_ms(100);
		long a = sys(__NR_accept4, l, 0, 0, 0);
		fx_exit(a < 0 ? 13 : 0);
	}
	if (child < 0) return 5;
	long c = sys(__NR_socket, 1, 1, 0);
	if (c < 0) return 6;
	long rv = sys(__NR_connect, c, &addr, alen);
	int crc = fx_wait(child);
	long want = restart ? 0 : -EINTR_;
	if (rv != want) { say_rv("connect", rv); return 150; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 151; }
	if (!abstract) unlink_path(rpath(1, "sock"));
	return crc ? 10 + (crc & 7) : 42;
}

/* ---- blocking sendto / sendmsg to a full datagram receiver ---- */

static int send_case(int use_msg, int restart)
{
	const char *p = rpath(1, "dgram");
	unlink_path(p);
	struct sun_ addr;
	long alen = set_addr(&addr, p, 0);
	long r = sys(__NR_socket, 1, 2 /* SOCK_DGRAM */, 0);
	long s = sys(__NR_socket, 1, 2, 0);
	if (r < 0 || s < 0) return 3;
	long rv = sys(__NR_bind, r, &addr, alen);
	if (rv < 0) { say_rv("bind", rv); return 4; }
	/* Fill the receiver's queue (max_dgram_qlen) from fillers that
	 * stay under their send buffers: a full send buffer would only
	 * wake at a quarter full, not after one recv. Full when a fresh
	 * filler's first send gets EAGAIN. */
	int full = 0;
	for (int k = 0; k < 256 && !full; k++) {
		long f = sys(__NR_socket, 1, 2, 0);
		if (f < 0) return 5;
		for (int i = 0; i < 64; i++) {
			rv = sys(__NR_sendto, f, "x", 1, MSG_DONTWAIT_, &addr,
				 alen);
			if (rv == -EAGAIN_) { full = i == 0; break; }
			if (rv != 1) { say_rv("fill sendto", rv); return 5; }
		}
	}
	if (!full) return 6;
	if (set_handler(SIGUSR1_, on_sig, restart ? SA_RESTART_ : 0) < 0)
		return 7;
	g_hits = 0;
	long me = sys(__NR_getpid);
	long child = fx_fork();
	if (child == 0) {
		sleep_ms(50);
		sys(__NR_kill, me, SIGUSR1_);
		if (!restart) fx_exit(0);
		sleep_ms(100);
		char b;
		fx_exit(sys(__NR_recvfrom, r, &b, 1, MSG_DONTWAIT_, 0, 0) == 1
			? 0 : 13);
	}
	if (child < 0) return 8;
	if (use_msg) {
		struct iov_ iov = { "y", 1 };
		struct msghdr_ m = { &addr, (int)alen, &iov, 1, 0, 0, 0 };
		rv = sys(__NR_sendmsg, s, &m, 0);
	} else {
		rv = sys(__NR_sendto, s, "y", 1, 0, &addr, alen);
	}
	int crc = fx_wait(child);
	long want = restart ? 1 : -EINTR_;
	if (rv != want) {
		say_rv(use_msg ? "sendmsg" : "sendto", rv);
		return 160;
	}
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 161; }
	unlink_path(p);
	return crc ? 10 + (crc & 7) : 42;
}

/* ---- x86_64 legacy waits (handed off as their modern siblings) ---- */

enum { L_SELECT, L_POLL, L_PAUSE, L_EPOLL_WAIT };

#if defined(__NR_select)
/* SIGALRM in `ms` via ITIMER_REAL; 0 cancels. */
static long arm_ms(long ms)
{
	long it[4] = { 0, 0, ms / 1000, (ms % 1000) * 1000 };
	return sys(__NR_setitimer, 0, it, 0);
}
#endif

static int legacy_wait(int kind)
{
#if defined(__NR_select)
	if (set_handler(SIGALRM_, on_sig, 0) < 0) return 3;
	long ep = sys(__NR_epoll_create1, 0);
	if (ep < 0) return 4;
	g_hits = 0;
	struct tv_ tv = { 0, 500000 };
	char ev[64];
	if (arm_ms(100) < 0) return 5;
	long rv;
	switch (kind) {
	case L_SELECT: rv = sys(__NR_select, 0, 0, 0, 0, &tv); break;
	case L_POLL: rv = sys(__NR_poll, 0, 0, 5000); break;
	case L_PAUSE: rv = sys(__NR_pause); break;
	default: rv = sys(__NR_epoll_wait, ep, ev, 1, 5000); break;
	}
	arm_ms(0);
	if (rv != -EINTR_) { say_rv("legacy wait", rv); return 170; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 171; }
	if (kind == L_SELECT) {
		long left = tv.sec * 1000000 + tv.usec;
		if (left < 250000 || left > 450000) {
			say_rv("select time left (us)", left);
			return 172;
		}
	}
	return 42;
#else
	(void)kind;
	say("signal_waits: no legacy waits here, skipping\n");
	return 42;
#endif
}

/* ---- termios2 sets on a pty ---- */

#define TCGETS2_    0x802C542AUL
#define TCSETSW2_   0x402C542CUL
#define TCSETSF2_   0x402C542DUL
#define TIOCGPTN_   0x80045430UL
#define TIOCSPTLCK_ 0x40045431UL
#define ICANON_ 0x2U
#define ECHO_   0x8U

/* c_lflag is the fourth u32 of struct termios2. */
static uint32_t lflag(const unsigned char *t)
{
	return (uint32_t)t[12] | (uint32_t)t[13] << 8 |
	       (uint32_t)t[14] << 16 | (uint32_t)t[15] << 24;
}

static void set_lflag(unsigned char *t, uint32_t v)
{
	t[12] = (unsigned char)v;
	t[13] = (unsigned char)(v >> 8);
	t[14] = (unsigned char)(v >> 16);
	t[15] = (unsigned char)(v >> 24);
}

static int termios2(void)
{
	long m = fx_open("/dev/ptmx", O_RDWR | O_NOCTTY_, 0);
	if (m < 0) { say_rv("open /dev/ptmx", m); return 3; }
	int zero = 0;
	unsigned int n = 0;
	if (sys(__NR_ioctl, m, TIOCSPTLCK_, &zero) < 0) return 4;
	if (sys(__NR_ioctl, m, TIOCGPTN_, &n) < 0) return 5;
	char name[32] = "/dev/pts/";
	char d[12];
	int i = 11;
	d[i] = 0;
	do { d[--i] = (char)('0' + n % 10); n /= 10; } while (n);
	for (int j = 0; d[i + j]; j++) name[9 + j] = d[i + j], name[10 + j] = 0;
	long s = fx_open(name, O_RDWR | O_NOCTTY_, 0);
	if (s < 0) { say_rv("open pts", s); return 6; }
	unsigned char t[44], back[44];
	long rv = sys(__NR_ioctl, s, TCGETS2_, t);
	if (rv == -EINVAL_ || rv == -ENOTTY_) {
		say("signal_waits: no TCGETS2, skipping\n");
		return 42;
	}
	if (rv < 0) { say_rv("TCGETS2", rv); return 7; }
	/* Pending output for the drain to wait on. */
	if (sys(__NR_write, s, "hi", 2) != 2) return 8;
	set_lflag(t, lflag(t) & ~(ECHO_ | ICANON_));
	if ((rv = sys(__NR_ioctl, s, TCSETSW2_, t)) != 0) {
		say_rv("TCSETSW2", rv); return 180;
	}
	if (sys(__NR_ioctl, s, TCGETS2_, back) < 0) return 181;
	if (lflag(back) & (ECHO_ | ICANON_)) {
		say_rv("lflag after TCSETSW2", lflag(back)); return 182;
	}
	/* Queue input, wait until the slave sees it, then flush it. */
	if (sys(__NR_write, m, "abc", 3) != 3) return 9;
	struct pollfd_ pf = { (int)s, 1, 0 };
	struct ts sec = { 1, 0 }, zero_ts = { 0, 0 };
	if (sys(__NR_ppoll, &pf, 1, &sec, 0, 8) != 1) return 183;
	set_lflag(t, lflag(t) | ECHO_);
	if ((rv = sys(__NR_ioctl, s, TCSETSF2_, t)) != 0) {
		say_rv("TCSETSF2", rv); return 184;
	}
	if (sys(__NR_ioctl, s, TCGETS2_, back) < 0) return 185;
	if ((lflag(back) & (ECHO_ | ICANON_)) != ECHO_) {
		say_rv("lflag after TCSETSF2", lflag(back)); return 186;
	}
	pf.revents = 0;
	if ((rv = sys(__NR_ppoll, &pf, 1, &zero_ts, 0, 8)) != 0) {
		say_rv("input after TCSETSF2 flush", rv); return 187;
	}
	return 42;
}

/* ---- fork-like clone ---- */

static char g_cstack[65536] __attribute__((aligned(16)));
static volatile int g_shared;

static int clone_child(void)
{
	volatile char probe = 0;
	uintptr_t a = (uintptr_t)&probe;
	if (a < (uintptr_t)g_cstack ||
	    a >= (uintptr_t)g_cstack + sizeof g_cstack)
		return 34;
	g_shared = 1;     /* separate memory: the parent must not see it */
	if (sys(__NR_getuid) < 0) return 35;   /* a trap on the new stack */
	return 33 + probe;
}

static int clone_stack(void)
{
	long pid = fx_clone_stack(17 /* SIGCHLD */,
				  g_cstack + sizeof g_cstack, clone_child);
	if (pid < 0) { say_rv("clone", pid); return 3; }
	int crc = fx_wait(pid);
	if (crc != 33) { say_rv("clone child", crc); return 190; }
	if (g_shared) return 191;
	return 42;
}

static volatile long g_fork_pid = -1;

static void on_sig_fork(int s)
{
	(void)s;
	g_hits++;
	g_fork_pid = fx_fork();
}

/* A handler forks while the FIFO open waits; parent and child both
 * return from it into an -EINTR open. */
static int fork_handler_fifo(void)
{
	if (set_handler(SIGUSR1_, on_sig_fork, 0) < 0) return 3;
	g_hits = 0;
	long sig = signaller(sys(__NR_getpid), SIGUSR1_, 50);
	if (sig < 0) return 4;
	long rv = fx_open(rpath(0, "fifo"), O_RDONLY, 0);
	if (g_fork_pid == 0) fx_exit(rv == -EINTR_ ? 0 : 15);
	int src = fx_wait(sig);
	if (g_fork_pid < 0) { say_rv("fork in handler", g_fork_pid); return 192; }
	int crc = fx_wait(g_fork_pid);
	if (rv != -EINTR_) { say_rv("fifo open", rv); return 193; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 194; }
	if (crc) { say_rv("fork child", crc); return 195; }
	return src ? 10 : 42;
}

/* ---- F_SETLKW on a high guest fd ---- */

static int setlkw(unsigned long flags);
static int g_high_fd;

static int setlkw_high(void)
{
	long rl[2];
	if (sys(__NR_prlimit64, 0, 7 /* RLIMIT_NOFILE */, 0, rl) < 0)
		return 200;
	if (rl[0] < 2048) {
		if (rl[1] < 2048) {
			say("signal_waits: RLIMIT_NOFILE too low, skipping\n");
			return 42;
		}
		rl[0] = 2048;
		if (sys(__NR_prlimit64, 0, 7, rl, 0) < 0) return 201;
	}
	g_high_fd = 1;
	return setlkw(0);
}

/* ---- F_SETLKW ---- */

/* A regular file to lock (argv[2]): Android's shell domain may not
 * lock memfds. */
static const char *g_lock_path;

static long make_memfd(void)
{
	if (!g_lock_path) return -2;
	return fx_open(g_lock_path, O_RDWR | O_CREAT, 0600);
}

static int setlkw(unsigned long flags)
{
	long fd = make_memfd();
	if (fd < 0) { say_rv("open lock file", fd); return 3; }
	long lfd = fd;
	if (g_high_fd) {
		lfd = sys(__NR_fcntl, fd, 0 /* F_DUPFD */, 1500);
		if (lfd < 1500) { say_rv("F_DUPFD 1500", lfd); return 202; }
	}
	int p[2];
	if (sys(__NR_pipe2, p, 0) < 0) return 4;
	long child = fx_fork();
	if (child == 0) {
		struct flock_ l = { 1 /* F_WRLCK */, 0, 0, 0, 0 };
		if (sys(__NR_fcntl, fd, 6 /* F_SETLK */, &l) < 0) fx_exit(3);
		sys(__NR_write, p[1], "x", 1);
		sleep_ms(300);
		fx_exit(0);
	}
	char c;
	if (sys(__NR_read, p[0], &c, 1) != 1) return 11;
	if (set_handler(SIGALRM_, on_sig, flags) < 0) return 5;
	g_hits = 0;
	long it[4] = { 0, 0, 0, 50000 };
	if (sys(__NR_setitimer, 0 /* ITIMER_REAL */, it, 0) < 0) return 6;
	struct flock_ l = { 1, 0, 0, 0, 0 };
	long rv = sys(__NR_fcntl, lfd, 7 /* F_SETLKW */, &l);
	long off[4] = { 0 };
	sys(__NR_setitimer, 0, off, 0);
	int crc = fx_wait(child);
	long want = flags & SA_RESTART_ ? 0 : -EINTR_;
	if (rv != want) { say_rv("F_SETLKW", rv); return 40; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 41; }
	if (crc != 0) return 12;
	return 42;
}

/* ---- listening socket ---- */

static long listener(struct sun_ *addr, long *alen)
{
	long l = sys(__NR_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
	if (l < 0) return l;
	struct sun_ a = { 1, { 0 } };
	long rv = sys(__NR_bind, l, &a, 2);   /* autobind */
	if (rv < 0) return rv;
	if ((rv = sys(__NR_listen, l, 4)) < 0) return rv;
	int n = sizeof *addr;
	if ((rv = sys(__NR_getsockname, l, addr, &n)) < 0) return rv;
	*alen = n;
	return l;
}

/* Client child: connect, send 'x', expect 'y'. */
static int client(const struct sun_ *addr, long alen)
{
	long c = sys(__NR_socket, 1, 1, 0);
	if (c < 0) return 13;
	if (sys(__NR_connect, c, addr, alen) < 0) return 14;
	if (sys(__NR_write, c, "x", 1) != 1) return 15;
	char b = 0;
	if (sys(__NR_read, c, &b, 1) != 1 || b != 'y') return 16;
	return 0;
}

/* ---- SIGTERM default action vs a blocked call ---- */

enum { B_SETLKW, B_ACCEPT4, B_PPOLL, B_ACCEPT, B_FIFO, B_CONNECT };

static long full_listener(struct sun_ *addr, long *alen, int abstract);
static const char *rpath(int slot, const char *name);

static int term_kill(int kind)
{
	long fd = -1, l = -1;
	struct sun_ addr;
	long alen;
	if (kind == B_SETLKW) {
		fd = make_memfd();
		if (fd < 0) { say_rv("open lock file", fd); return 3; }
		struct flock_ lk = { 1, 0, 0, 0, 0 };
		if (sys(__NR_fcntl, fd, 6, &lk) < 0) return 4;
	}
	if (kind == B_ACCEPT4 || kind == B_ACCEPT) {
		l = listener(&addr, &alen);
		if (l < 0) { say_rv("listener", l); return 5; }
	}
	if (kind == B_CONNECT) {
		l = full_listener(&addr, &alen, 0);
		if (l < 0) { say_rv("full listener", l); return 5; }
	}
	long child = fx_fork();
	if (child == 0) {
		struct flock_ lk = { 1, 0, 0, 0, 0 };
		uint64_t m = BIT(SIGSYS_) | BIT(SIGUSR1_);
		switch (kind) {
		case B_SETLKW: sys(__NR_fcntl, fd, 7, &lk); break;
		case B_ACCEPT4: sys(__NR_accept4, l, 0, 0, 0); break;
		case B_PPOLL: sys(__NR_ppoll, 0, 0, 0, &m, 8); break;
#if defined(__NR_accept)
		case B_ACCEPT: sys(__NR_accept, l, 0, 0); break;
#endif
		case B_FIFO: fx_open(rpath(0, "fifo"), O_RDONLY, 0); break;
		case B_CONNECT: {
			long c = sys(__NR_socket, 1, 1, 0);
			sys(__NR_connect, c, &addr, alen);
			break;
		}
		}
		fx_exit(9);
	}
	if (child < 0) return 6;
	sleep_ms(150);
	sys(__NR_kill, child, SIGTERM_);
	int st = 0;
	for (int i = 0; i < 40; i++) {
		long r = sys(__NR_wait4, child, &st, 1 /* WNOHANG */, 0);
		if (r == child) {
			if ((st & 0x7f) == SIGTERM_) return 42;
			say_rv("blocker status", st);
			return (st & 0x7f) ? 52 : 51;
		}
		sleep_ms(50);
	}
	say("signal_waits: blocker ignored SIGTERM\n");
	sys(__NR_kill, child, SIGKILL_);
	sys(__NR_wait4, child, &st, 0, 0);
	return 50;
}

/* ---- accept / accept4 vs signals ---- */

static long do_accept(int legacy, long l, void *addr, int *alen)
{
#if defined(__NR_accept)
	if (legacy) return sys(__NR_accept, l, addr, alen);
#else
	(void)legacy;
#endif
	return sys(__NR_accept4, l, addr, alen, 0);
}

enum { A_EINTR, A_RESTART, A_STOPCONT };

static int accept_case(int legacy, int mode)
{
#if !defined(__NR_accept)
	if (legacy) {
		say("signal_waits: no legacy accept here, skipping\n");
		return 42;
	}
#endif
	struct sun_ addr;
	long alen;
	long l = listener(&addr, &alen);
	if (l < 0) { say_rv("listener", l); return 3; }
	if (set_handler(SIGUSR1_, on_sig, mode == A_RESTART ? SA_RESTART_ : 0)
	    < 0)
		return 4;
	g_hits = 0;
	long me = sys(__NR_getpid);
	long child = fx_fork();
	if (child == 0) {
		sleep_ms(50);
		if (mode == A_STOPCONT) {
			sys(__NR_kill, me, SIGSTOP_);
			sleep_ms(100);
			sys(__NR_kill, me, SIGCONT_);
		} else {
			sys(__NR_kill, me, SIGUSR1_);
		}
		if (mode == A_EINTR) fx_exit(0);
		sleep_ms(100);
		fx_exit(client(&addr, alen));
	}
	if (child < 0) return 5;
	struct sun_ peer;
	int plen = sizeof peer;
	peer.family = 0xffff;
	long rv = do_accept(legacy, l, &peer, &plen);
	if (mode == A_EINTR) {
		int crc = fx_wait(child);
		if (rv != -EINTR_) { say_rv("accept", rv); return 90; }
		if (g_hits != 1) return 91;
		return crc ? 10 : 42;
	}
	if (rv < 0) {
		say_rv("accept", rv);
		sys(__NR_kill, child, SIGKILL_);
		fx_wait(child);
		return 92;
	}
	char b = 0;
	long n = sys(__NR_read, rv, &b, 1);
	sys(__NR_write, rv, "y", 1);
	int crc = fx_wait(child);
	if (n != 1 || b != 'x') return 93;
	if (crc) { say_rv("client", crc); return 94; }
	if (g_hits != (mode == A_RESTART)) { say_rv("hits", g_hits); return 95; }
	if (peer.family != 1 || plen != 2) {
		say_rv("peer family", peer.family);
		say_rv("peer len", plen);
		return 96;
	}
	return 42;
}

/* ---- driver ---- */

static int run(const char *c)
{
	if (fx_streq(c, "ppoll")) return repro(K_PPOLL, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "pselect6"))
		return repro(K_PSELECT6, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "epoll_pwait"))
		return repro(K_EPOLL_PWAIT, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "epoll_pwait2"))
		return repro(K_EPOLL_PWAIT2, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "rt_sigsuspend"))
		return repro(K_RT_SIGSUSPEND, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "io_pgetevents"))
		return repro(K_IO_PGETEVENTS, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "null_mask")) return null_mask();
	if (fx_streq(c, "mask_errors")) return mask_errors();
	if (fx_streq(c, "mask_overflow")) return mask_overflow();
	if (fx_streq(c, "setlkw_eintr")) return setlkw(0);
	if (fx_streq(c, "setlkw_restart")) return setlkw(SA_RESTART_);
	if (fx_streq(c, "term_setlkw")) return term_kill(B_SETLKW);
	if (fx_streq(c, "term_accept4")) return term_kill(B_ACCEPT4);
	if (fx_streq(c, "term_ppoll")) return term_kill(B_PPOLL);
	if (fx_streq(c, "term_accept")) {
#if defined(__NR_accept)
		return term_kill(B_ACCEPT);
#else
		say("signal_waits: no legacy accept here, skipping\n");
		return 42;
#endif
	}
	if (fx_streq(c, "accept4_eintr")) return accept_case(0, A_EINTR);
	if (fx_streq(c, "accept4_restart")) return accept_case(0, A_RESTART);
	if (fx_streq(c, "accept4_stopcont")) return accept_case(0, A_STOPCONT);
	if (fx_streq(c, "accept_eintr")) return accept_case(1, A_EINTR);
	if (fx_streq(c, "accept_restart")) return accept_case(1, A_RESTART);
	if (fx_streq(c, "accept_stopcont")) return accept_case(1, A_STOPCONT);
	if (fx_streq(c, "fifo_eintr")) return fifo_eintr();
	if (fx_streq(c, "fifo_restart")) return fifo_restart();
	if (fx_streq(c, "fifo_nonblock")) return fifo_nonblock();
	if (fx_streq(c, "term_fifo")) return term_kill(B_FIFO);
	if (fx_streq(c, "exec_fifo")) return exec_fifo();
	if (fx_streq(c, "connect_eintr")) return connect_case(0, 0);
	if (fx_streq(c, "connect_restart")) return connect_case(1, 0);
	if (fx_streq(c, "connect_abstract_eintr")) return connect_case(0, 1);
	if (fx_streq(c, "term_connect")) return term_kill(B_CONNECT);
	if (fx_streq(c, "sendto_eintr")) return send_case(0, 0);
	if (fx_streq(c, "sendto_restart")) return send_case(0, 1);
	if (fx_streq(c, "sendmsg_eintr")) return send_case(1, 0);
	if (fx_streq(c, "sendmsg_restart")) return send_case(1, 1);
	if (fx_streq(c, "legacy_select")) return legacy_wait(L_SELECT);
	if (fx_streq(c, "legacy_poll")) return legacy_wait(L_POLL);
	if (fx_streq(c, "legacy_pause")) return legacy_wait(L_PAUSE);
	if (fx_streq(c, "legacy_epoll_wait")) return legacy_wait(L_EPOLL_WAIT);
	if (fx_streq(c, "termios2")) return termios2();
	if (fx_streq(c, "clone_stack")) return clone_stack();
	if (fx_streq(c, "fork_handler_fifo")) return fork_handler_fifo();
	if (fx_streq(c, "setlkw_high_fd")) return setlkw_high();
	return 2;
}

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 2;
	if (argc >= 3) g_lock_path = argv[2];
	if (argc >= 4) g_dir = argv[3];
	long me = sys(__NR_getpid);
	long wd = fx_fork();
	if (wd == 0) {
		sleep_ms(10000);
		say("signal_waits: watchdog fired\n");
		sys(__NR_kill, me, SIGKILL_);
		fx_exit(0);
	}
	int rc = run(argv[1]);
	if (wd > 0) {
		sys(__NR_kill, wd, SIGKILL_);
		sys(__NR_wait4, wd, 0, 0, 0);
	}
	return rc;
}
