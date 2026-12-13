/* AF_UNIX socket address translation.
 *
 * `bind(2)` and `connect(2)` take the path INSIDE a `struct sockaddr_un`,
 * not as a separate path argument the kernel resolves through *at-style
 * APIs. The kernel reads `sun_path` directly from the userspace
 * sockaddr and resolves it against the calling task's filesystem
 * namespace — bypassing every translation rule we apply through the
 * dispatch path.
 *
 * Symptom that pushed this in: `pacman-key --init` runs `gpg-agent
 * --daemon`, which calls `bind(fd, &(struct sockaddr_un){.sun_path =
 * "/root/.gnupg/S.gpg-agent"}, ...)`. Without translation the kernel
 * looks for `/root/` on the host, returns -ENOENT, and gpg-agent
 * exits 2.
 *
 * Translation strategy: rebuild the sockaddr on the handler stack with
 * a host path for the translated target. `sun_path` is 108 bytes
 * including the trailing NUL, and the
 * production install prefix (/data/data/me.phie.tawc/distros/<id>/
 * rootfs, ~45+ bytes) is spent on every translated path — guest paths
 * that are fine natively would fail with ENAMETOOLONG only under long
 * install prefixes. So the rendering is tiered:
 *
 *   1. `<host_prefix>/<suffix>` — preferred (see render_host_path).
 *   2. `/proc/self/fd/<base_fd>/<suffix>` — when tier 1 overflows or
 *      no host prefix is known. base_fd is the long-lived rootfs/bind
 *      fd, so no fd churn and the string reverse-translates statelessly.
 *   3. `/proc/self/fd/<parent_fd>/<leaf>` — when the suffix itself is
 *      long: anchor an O_PATH fd at the leaf's parent, ~20 bytes plus
 *      the leaf regardless of prefix or guest-path depth. See
 *      render_parent_fd_path for the fd's lifetime.
 *
 * -ENAMETOOLONG only remains for a leaf too long for tier 3 — a path
 * the kernel could not bind natively either, give or take a few bytes.
 *
 * Abstract sockets (`sun_path[0] == '\0'`) and non-AF_UNIX families
 * pass through unchanged.
 *
 * The recvmsg msg_name / recvfrom src_addr datagram source address is
 * deliberately NOT reverse-translated. msg_name lives inside the guest
 * msghdr, so the seccomp filter can't trap conditionally, and recvmsg
 * is the hottest receive syscall in the system (every Wayland/X11/dbus
 * message) — trapping it would tax all guest receive traffic to cover
 * datagrams from peers that explicitly bound a filesystem path, which
 * no known consumer reads (glibc syslog and sd_notify senders don't
 * bind). Revisit if a workload does path-addressed datagram
 * request/reply: the symptom is vanishing replies, because the
 * host-path source address gets forward-translated again by sendto.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <ucontext.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "rtnl_emu.h"
#include "syscalls_socket.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"
#include "ipc.h"
#include "rescue.h"
#include "resume.h"
#include "usercopy.h"

#define AF_UNIX_FAMILY  1
#define AF_NETLINK_FAMILY  16
#define NETLINK_ROUTE_PROTO 0
#define NETLINK_AUDIT_PROTO 9
#define NETLINK_KOBJECT_UEVENT_PROTO 15
#define SOL_SOCKET_LEVEL 1
#define SO_PEERCRED_OPT 17
#define SCM_CREDENTIALS_TYPE 2
#define SOCK_TYPE_MASK  0xf
#define SOCK_DGRAM_TYPE 2
#define SOCK_RAW_TYPE   3

/* Kernel ABI layouts, mirrored so no libc socket header is needed. */
struct tawc_sockaddr_nl {
	uint16_t nl_family;
	uint16_t nl_pad;
	uint32_t nl_pid;
	uint32_t nl_groups;
};

struct tawc_sockaddr_un {
	uint16_t sun_family;
	char     sun_path[108];
};

/* Uevent-monitor stub sockets (issue: sdl-haptic-udev-netlink-kills-
 * video-init).
 *
 * `socket(AF_NETLINK, *, NETLINK_KOBJECT_UEVENT)` is denied to
 * untrusted_app by Android's SELinux policy (EACCES), and libudev
 * treats that as fatal: `udev_monitor_new_from_netlink()` returns NULL,
 * so `SDL_UDEV_Init()` fails, so `SDL_INIT_HAPTIC` fails — and SDL3's
 * SDL_Init is atomic, tearing the already-initialized video subsystem
 * back down. Net effect: any SDL game whose main `SDL_Init` asks for
 * video and haptic together dies reporting "Video subsystem has not
 * been initialized" (DOOM Retro does; SuperTuxKart inits haptic
 * separately and only logs a warning).
 *
 * When the kernel denies the socket we hand back an AF_UNIX datagram
 * socket that nothing ever sends to: creation succeeds, reads block /
 * EAGAIN forever, poll never fires. That is a truthful emulation, not
 * a lie — an app uid genuinely cannot receive device hotplug events on
 * Android, and it matches how libudev already behaves in a container
 * (device-monitor.c drops to MONITOR_GROUP_NONE when no udevd is
 * running, so the socket exists but is subscribed to nothing).
 * Consumers then enumerate zero devices, which is what a desktop with
 * no force-feedback hardware looks like.
 *
 * We only substitute after the real syscall fails with EACCES/EPERM, so
 * on a host where netlink works the guest keeps the real socket and
 * real events.
 *
 * The stub (tawcroot_stub_open) is recognized by its name, so libudev's
 * remaining calls work out: `setsockopt(SO_PASSCRED)` is native on
 * AF_UNIX, `bind()` of a sockaddr_nl is answered 0 (see handle_bind),
 * and `getsockname()` reports a synthesized sockaddr_nl (see
 * getname_with_reverse) so `monitor_set_nl_address()` succeeds. */

/* Render `<host_prefix>/<suffix>` into `dst`. Used when we know the
 * host-absolute path of the base directory; the kernel's namei resolves
 * a regular path uniformly, sidestepping the AF_UNIX-specific quirk
 * where `/proc/self/fd/N/...` namei works for stat/open but returns
 * ENOENT for bind/connect on some Android kernel + app-sandbox combos
 * (see tawcroot-gpg-agent-hangs-from-app-context fix). Returns byte
 * count excluding NUL, or -ENAMETOOLONG if it doesn't fit in `cap`. */
static long render_host_path(char *dst, size_t cap, int base_fd,
                             const char *suffix)
{
	long n = tawcroot_view_fd_host_path(base_fd, dst, cap);
	if (n < 0) return n;
	size_t i = (size_t)n;
	long e = 0;
	if (suffix && suffix[0]) {
		e = tawc_str_append(dst, cap, &i, "/");
		if (!e) e = tawc_str_append(dst, cap, &i, suffix);
	}
	return e ? e : (long)i;
}

/* Parent-dir anchors for over-budget bind paths (tier 3).
 *
 * For AF_UNIX pathname sockets the kernel stores the sockaddr bytes
 * passed to bind verbatim and hands them back from getsockname/
 * getpeername/accept. A tier-3 string embeds a parent-dir fd, so
 * reverse translation needs that fd to still be open (readlink of
 * /proc/self/fd/<fd> recovers the parent's host path). bind therefore
 * reserves its parent fd (guest-unclosable, hidden from /proc/self/fd
 * listings) and records it here for the life of the process image.
 * Entries dedup by (dev, ino): a daemon binding several sockets in one
 * directory (gpg-agent) consumes one slot.
 *
 * connect/sendto/sendmsg keep theirs here too when they are handed
 * off to guest context, where the call runs after the handler is gone;
 * in the handler their parent fd is transient (closed via *close_fd).
 *
 * Same lock-free discipline as tawcroot_reserved_fds: write the slot,
 * publish the count with release order; handler-context readers load
 * with acquire. Table-full / reserve failure degrades to the transient
 * fd: the bind itself still works, only the reverse translation of its
 * getsockname string is lost (the guest sees the raw tier-3 spelling).
 * Reserved fds are CLOEXEC and this table dies with the process image,
 * so a stale tier-3 string surviving an execve finds no entry and is
 * passed through untouched instead of being readlinked through an
 * unrelated, reused fd number. */
#define TAWC_MAX_SOCK_PARENTS 16

static struct {
	int      fd;
	uint64_t dev;
	uint64_t ino;
} sock_parents[TAWC_MAX_SOCK_PARENTS];
static size_t n_sock_parents;

static int g_sock_parents_lock;

static void sock_parents_lock(void)
{
	while (__atomic_exchange_n(&g_sock_parents_lock, 1, __ATOMIC_ACQUIRE))
		(void)TAWC_RAW(TAWC_SYS_futex, (long)&g_sock_parents_lock,
			       128 /* WAIT_PRIVATE */, 1, 0, 0, 0);
}

static void sock_parents_unlock(void)
{
	__atomic_store_n(&g_sock_parents_lock, 0, __ATOMIC_RELEASE);
	(void)TAWC_RAW(TAWC_SYS_futex, (long)&g_sock_parents_lock,
		       128 | 1 /* WAKE_PRIVATE */, 1, 0, 0, 0);
}

static int sock_parent_find(uint64_t dev, uint64_t ino)
{
	size_t n = __atomic_load_n(&n_sock_parents, __ATOMIC_ACQUIRE);
	for (size_t i = 0; i < n; i++) {
		if (sock_parents[i].dev == dev && sock_parents[i].ino == ino)
			return sock_parents[i].fd;
	}
	return -1;
}

static int sock_parent_fd_known(int fd)
{
	size_t n = __atomic_load_n(&n_sock_parents, __ATOMIC_ACQUIRE);
	for (size_t i = 0; i < n; i++) {
		if (sock_parents[i].fd == fd) return 1;
	}
	return 0;
}

void tawcroot_socket_reset(void)
{
	n_sock_parents = 0;
}

/* A fork child: a parent thread may have held the writers' lock. */
void tawcroot_socket_after_fork(void)
{
	if (g_sock_parents_lock) g_sock_parents_lock = 0;
}

/* Tier-3 rendering: `/proc/self/fd/<parent_fd>/<leaf>`. `persist`
 * (bind) reserves the parent fd and records it in sock_parents;
 * otherwise the fd is handed back through *close_fd for the caller to
 * close after the syscall. Suffixes without a '/' would re-render the
 * already-overflowed tier-2 string, so they stay -ENAMETOOLONG. */
static long render_parent_fd_path(char *dst, size_t cap, int base_fd,
				  const char *suffix, int persist,
				  int *close_fd)
{
	long last = -1;
	for (long i = 0; suffix[i]; i++) {
		if (suffix[i] == '/') last = i;
	}
	if (last < 0) return TAWC_ENAMETOOLONG;

	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *parent = scratch->buf[0];
	if (last >= TAWCROOT_PATH_SCRATCH_SIZE) return TAWC_ENAMETOOLONG;
	for (long i = 0; i < last; i++) parent[i] = suffix[i];
	parent[last] = '\0';
	const char *leaf = suffix + last + 1;

	long pfd = tawc_openat(base_fd, parent,
			       O_PATH | O_CLOEXEC | O_DIRECTORY, 0);
	if (pfd < 0) return pfd;

	if (persist) {
		struct stat st;
		if (TAWC_RAW(TAWC_SYS_fstat, pfd, (long)&st, 0, 0, 0, 0) == 0) {
			int known = sock_parent_find(st.st_dev, st.st_ino);
			if (known >= 0) {
				tawc_close((int)pfd);
				return tawc_proc_fd_path(dst, cap, known, leaf);
			}
			/* Writers serialize; readers stay lock-free. */
			sock_parents_lock();
			int again = sock_parent_find(st.st_dev, st.st_ino);
			size_t n = n_sock_parents;
			long r = -1;
			if (again < 0 && n < TAWC_MAX_SOCK_PARENTS)
				r = tawcroot_fd_reserve((int)pfd);
			if (r >= 0) {
				sock_parents[n].fd  = (int)r;
				sock_parents[n].dev = st.st_dev;
				sock_parents[n].ino = st.st_ino;
				__atomic_store_n(&n_sock_parents, n + 1,
						 __ATOMIC_RELEASE);
			}
			sock_parents_unlock();
			if (again >= 0) {
				tawc_close((int)pfd);
				return tawc_proc_fd_path(dst, cap, again, leaf);
			}
			if (r >= 0)
				return tawc_proc_fd_path(dst, cap, (int)r, leaf);
		}
		/* fstat failed / table full / reserve failed: fall through
		 * to the transient fd — bind still works, reverse
		 * translation of this socket's name is lost; a handoff
		 * caller completes in the handler instead. */
	}
	long m = tawc_proc_fd_path(dst, cap, (int)pfd, leaf);
	if (m < 0) {
		tawc_close((int)pfd);
		return m;
	}
	*close_fd = (int)pfd;
	return m;
}

/* Build a translated sockaddr_un from a guest one. Reads `addrlen`
 * bytes of guest sockaddr at `guest_addr`, and if it's a pathname
 * AF_UNIX address, rewrites the path inside the rootfs view into
 * `un_out`, setting `*out_len` to the new addrlen. Returns:
 *   1  — translated (use un_out / *out_len)
 *   0  — pass through unchanged (non-UNIX, abstract, nameless)
 *  <0  — -errno
 * Shared by bind/connect and sendto/sendmsg. `persist` marks a bind
 * (create mode; tier-3 parent fds are kept for reverse translation).
 * `keep_parent` keeps a tier-3 parent fd too, for a call handed off to
 * guest context, which must not depend on an fd we close afterwards.
 * *close_fd is set to a transient fd the caller must close after
 * issuing the syscall, or -1 (also when keeping failed). */
static long translate_unix_sockaddr(const void *guest_addr, long addrlen,
				    struct tawc_sockaddr_un *un_out,
				    long *out_len, int persist, int keep_parent,
				    int *close_fd)
{
	*close_fd = -1;
	if (!guest_addr || addrlen < (long)sizeof(uint16_t)) return 0;
	long full_len = addrlen;
	if (addrlen > (long)sizeof(struct tawc_sockaddr_un))
		addrlen = sizeof(struct tawc_sockaddr_un);

	struct tawc_sockaddr_un un_in;
	long e = tawc_copy_from_guest(&un_in, (size_t)addrlen, guest_addr);
	if (e < 0) return TAWC_EFAULT;

	if (un_in.sun_family != AF_UNIX_FAMILY) return 0;
	/* The kernel's unix_validate_addr. */
	if (full_len > (long)sizeof(struct tawc_sockaddr_un)) return TAWC_EINVAL;

	long path_bytes = addrlen - (long)sizeof(uint16_t);
	if (path_bytes <= 0) return 0;            /* nameless / autobind */
	if (un_in.sun_path[0] == '\0') {         /* abstract socket */
		/* The IPC broker's name is tawcroot's own. */
		if (tawcroot_ipc_reserved_name(un_in.sun_path, path_bytes))
			return persist ? TAWC_EADDRINUSE : TAWC_ECONNREFUSED;
		return 0;
	}

	if (path_bytes > (long)sizeof un_in.sun_path)
		path_bytes = sizeof un_in.sun_path;
	char guest_path[109];
	long pl = 0;
	while (pl < path_bytes && un_in.sun_path[pl] != '\0') {
		guest_path[pl] = un_in.sun_path[pl];
		pl++;
	}
	guest_path[pl] = '\0';

	/* Mode/intent split per caller: bind() creates the socket file —
	 * PARENT_CREATE (forced write intent) is correct, and an RO bind
	 * dst refuses with EROFS like the kernel. connect/sendto/sendmsg
	 * only *reach* an existing socket: FOLLOW + READ, so connecting to
	 * a socket inside an RO bind stays legal. FOLLOW is independently
	 * more kernel-faithful for connect — the kernel follows a leaf
	 * symlink when connecting, PARENT_CREATE does not. */
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *suffix = scratch->buf[0];
	tawcroot_path_result r = tawcroot_path_translate(
		guest_path, suffix, TAWCROOT_PATH_SCRATCH_SIZE,
		persist ? TAWCROOT_PATH_PARENT_CREATE : TAWCROOT_PATH_FOLLOW,
		persist ? TAWCROOT_PATH_INTENT_WRITE
			: TAWCROOT_PATH_INTENT_READ);
	if (r.err) return r.err;

	un_out->sun_family = AF_UNIX_FAMILY;
	/* The base fd's host prefix (the rootfs or a bind src), else
	 * /proc/self/fd/N. */
	long n = render_host_path(un_out->sun_path, sizeof un_out->sun_path,
				  r.base_fd, suffix);
	if (n == TAWC_ENOENT || n == TAWC_ENAMETOOLONG)
		n = tawc_proc_fd_path(un_out->sun_path, sizeof un_out->sun_path,
				      r.base_fd, suffix);
	if (n == TAWC_ENAMETOOLONG)
		n = render_parent_fd_path(un_out->sun_path,
					  sizeof un_out->sun_path,
					  r.base_fd, suffix,
					  persist || keep_parent, close_fd);
	if (n < 0) return n;
	*out_len = (long)sizeof(uint16_t) + n + 1;
	return 1;
}

/* Common bind/connect translator. `nr` is the syscall to issue
 * (TAWC_SYS_bind or TAWC_SYS_connect); the ABI is identical. */
static long do_translate_unix_addr(int nr, const tawcroot_syscall_args *args)
{
	struct tawc_sockaddr_un un_out;
	long new_addrlen;
	int close_fd;
	/* addrlen is an int to the kernel. */
	long t = translate_unix_sockaddr(
		(const void *)(uintptr_t)args->b, (long)(int)args->c,
		&un_out, &new_addrlen, nr == TAWC_SYS_bind, 0, &close_fd);
	if (t < 0) return t;
	if (t == 0)
		return TAWC_RAW(nr, args->a, args->b, args->c, 0, 0, 0);
	long rv = TAWC_RAW(nr, args->a, (long)&un_out, new_addrlen, 0, 0, 0);
	if (close_fd >= 0) tawc_close(close_fd);
	return rv;
}

/* Expand a tier-2/3 `/proc/self/fd/<n>/<rest>` spelling into the full
 * host path in `out`. Only fds we planted are followed: the rootfs/bind
 * base fds (host prefix known statelessly) and recorded sock_parents
 * (readlink of the still-open reserved fd). Anything else — including
 * a stale tier-3 string whose fd died with an execve — returns <0 and
 * the caller leaves the address untouched. Returns the expanded
 * length. */
static long expand_proc_fd_sun_path(const char *host, long hl,
				    char *out, size_t out_cap)
{
	static const char pfx[] = "/proc/self/fd/";
	const long pfx_len = (long)sizeof pfx - 1;
	if (hl <= pfx_len) return TAWC_ENOENT;
	for (long i = 0; i < pfx_len; i++) {
		if (host[i] != pfx[i]) return TAWC_ENOENT;
	}

	long i = pfx_len;
	long fd = 0;
	int digits = 0;
	while (i < hl && host[i] >= '0' && host[i] <= '9') {
		fd = fd * 10 + (host[i] - '0');
		if (fd > 0x7fffffff) return TAWC_ENOENT;
		i++;
		digits++;
	}
	if (!digits || i >= hl || host[i] != '/') return TAWC_ENOENT;
	const char *rest = host + i + 1;

	size_t pos = 0;
	long e = tawcroot_view_fd_host_path((int)fd, out, out_cap);
	if (e >= 0) {
		pos = (size_t)e;
		e = 0;
	} else if (e != TAWC_ENOENT) {
		return e;
	} else if (sock_parent_fd_known((int)fd)) {
		e = tawcroot_proc_fd_to_host_path((int)fd, out, out_cap);
		if (e < 0) return e;
		pos = (size_t)e;
		e = 0;
	} else {
		return TAWC_ENOENT;
	}
	if (!e) e = tawc_str_append(out, out_cap, &pos, "/");
	if (!e) e = tawc_str_append(out, out_cap, &pos, rest);
	return e ? e : (long)pos;
}

/* Reverse-translate a HOST sockaddr_un the kernel wrote into an out
 * param back into the guest view, in place. `kern_addr` holds the
 * kernel's sockaddr and `*kern_lenp` its addrlen; on a successful
 * rewrite the guest-view sockaddr replaces it and *kern_lenp updates.
 * A non-pathname / outside-view address is left untouched. The kernel
 * truncates sun_path to fit the guest buffer; we match by truncating
 * the guest path to 108 bytes. */
static void reverse_translate_unix_sockaddr(struct tawc_sockaddr_un *kern_addr,
					    long *kern_lenp)
{
	long klen = *kern_lenp;
	if (klen < (long)sizeof(uint16_t)) return;
	if (kern_addr->sun_family != AF_UNIX_FAMILY) return;
	long path_bytes = klen - (long)sizeof(uint16_t);
	if (path_bytes <= 0) return;
	if (kern_addr->sun_path[0] == '\0') return;  /* abstract */

	if (path_bytes > (long)sizeof kern_addr->sun_path)
		path_bytes = sizeof kern_addr->sun_path;
	char host[109];
	long hl = 0;
	while (hl < path_bytes && kern_addr->sun_path[hl] != '\0') {
		host[hl] = kern_addr->sun_path[hl];
		hl++;
	}
	host[hl] = '\0';

	/* A tier-2/3 /proc/self/fd spelling (bound over-budget) expands
	 * to its full host path first; the prefix walk below then maps
	 * it into the guest view like any other host path. */
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *full = scratch->buf[0];
	const char *hp = host;
	long fl = expand_proc_fd_sun_path(host, hl, full,
					  TAWCROOT_PATH_SCRATCH_SIZE);
	if (fl > 0) {
		hp = full;
		hl = fl;
	}

	char guest[109];
	long gn = tawcroot_host_path_to_guest_abs(hp, (size_t)hl,
						  guest, sizeof guest);
	if (gn < 0) return;  /* outside the view — leave host path as-is */

	if (gn > (long)sizeof kern_addr->sun_path)
		gn = sizeof kern_addr->sun_path;  /* kernel-style truncation */
	for (long i = 0; i < gn; i++) kern_addr->sun_path[i] = guest[i];
	if (gn < (long)sizeof kern_addr->sun_path)
		kern_addr->sun_path[gn] = '\0';
	*kern_lenp = (long)sizeof(uint16_t) + gn +
		(gn < (long)sizeof kern_addr->sun_path ? 1 : 0);
}

/* sa_family of a guest sockaddr, or -1 when there is none. */
static int guest_family(uint64_t addr, uint64_t len)
{
	uint16_t fam;
	if (!addr || (long)len < (long)sizeof fam) return -1;
	if (tawc_copy_from_guest(&fam, sizeof fam,
				 (const void *)(uintptr_t)addr) != 0)
		return -1;
	return fam;
}

/* uevent and rtnl stubs are AF_UNIX sockets, so the guest's `bind()`
 * of a sockaddr_nl would fail EINVAL (and libudev takes its monitor
 * down with it). Answer 0 instead; a real netlink fd gets the kernel's
 * own answer. */
static long handle_bind(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	int fd = (int)args->a;
	if (guest_family(args->b, args->c) == AF_NETLINK_FAMILY) {
		if (tawcroot_stub_fd_is(0, fd)) return 0;
	}
	return do_translate_unix_addr(TAWC_SYS_bind, args);
}

/* Blocking sockets: connect (a TCP handshake, a full unix backlog),
 * sendto and sendmsg (a full buffer) can wait without bound, so on a
 * blocking socket without MSG_DONTWAIT they run as handoffs (resume.h)
 * in guest context, where signals interrupt and restart them natively.
 * Non-blocking calls, and the rtnl stubs (internal sockets whose
 * failures rtnl_emu answers), complete in the handler. */
#define TAWC_MSG_DONTWAIT 0x40

static int sock_may_block(int fd, long flags)
{
	if (flags & TAWC_MSG_DONTWAIT) return 0;
	if (tawcroot_stub_fd_is(TAWC_STUB_RTNL, fd)) return 0;
	long fl = tawc_fcntl(fd, F_GETFL, 0);
	return fl >= 0 && !(fl & O_NONBLOCK);
}

static void sock_args(const tawcroot_syscall_args *x, long a[6])
{
	a[0] = x->a; a[1] = x->b; a[2] = x->c;
	a[3] = x->d; a[4] = x->e; a[5] = x->f;
}

/* A failed handed-off call that a DAC-override rescue might fix (an
 * EACCES on the path) is re-run through it, in the handler. */
static long sock_post(ucontext_t *uc, long rv,
		      const tawcroot_syscall_args *orig, void *scratch,
		      size_t len)
{
	(void)scratch;
	(void)len;
	return tawcroot_rescue_retry(orig, uc, rv);
}

/* Hand off `nr` with sockaddr argument `ai` (length in `ai + 1`)
 * translated into the slot's scratch. `addr`/`addrlen` are the guest's.
 * Returns 1 with *rv set when it handled the call, 0 to complete in the
 * handler (no slot, or a tier-3 parent fd that could not be kept). */
static int sock_handoff_addr(const tawcroot_syscall_args *args,
			     ucontext_t *uc, int ai, long addr, long addrlen,
			     long *rv)
{
	long a[6];
	sock_args(args, a);
	struct tawc_handoff h;
	if (tawcroot_handoff_begin(&h) < 0) return 0;
	struct tawc_sockaddr_un *un = h.scratch;
	long new_len;
	int close_fd;
	long t = translate_unix_sockaddr((const void *)(uintptr_t)addr,
					 addrlen, un, &new_len, 0, 1,
					 &close_fd);
	if (t < 0 || close_fd >= 0) {
		tawcroot_handoff_cancel(&h);
		if (close_fd >= 0) tawc_close(close_fd);
		if (t >= 0) return 0;
		*rv = t;
		return 1;
	}
	size_t len = 0;
	if (t == 1) {
		a[ai] = (long)(uintptr_t)un;
		a[ai + 1] = new_len;
		len = (size_t)new_len;
	}
	*rv = tawcroot_handoff_commit(uc, &h, args->nr, a,
				      TAWC_HANDOFF_POST_SOCK, len);
	return 1;
}

/* connect() of an rtnl stub to the kernel's sockaddr_nl fails EINVAL
 * on the AF_UNIX socket; the real one would have succeeded. */
static long handle_connect(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	long hrv;
	if (sock_may_block((int)args->a, 0) &&
	    sock_handoff_addr(args, uc, 1, args->b, (long)(int)args->c, &hrv))
		return hrv;
	long rv = do_translate_unix_addr(TAWC_SYS_connect, args);
	if (rv < 0 && guest_family(args->b, args->c) == AF_NETLINK_FAMILY &&
	    tawcroot_stub_fd_is(TAWC_STUB_RTNL, (int)args->a))
		return 0;
	return rv;
}

/* A send on an rtnl stub fails natively: EINVAL with a sockaddr_nl;
 * without an address ENOTCONN, EPIPE once connected to rtnl_emu's
 * writer (SHUT_RD), ECONNREFUSED if that writer is gone. rtnl_emu
 * answers it instead. Only failed sends get here, so the hot path pays
 * nothing. */
static long rtnl_send_fallback(int fd, long rv,
			       const struct tawc_rtnl_iov *iov, size_t n)
{
	if ((rv != TAWC_ENOTCONN && rv != TAWC_EINVAL && rv != TAWC_EPIPE &&
	     rv != TAWC_ECONNREFUSED) ||
	    !tawcroot_stub_fd_is(TAWC_STUB_RTNL, fd))
		return rv;
	return tawcroot_rtnl_send(fd, iov, n);
}

/* sendto(fd, buf, len, flags, dest_addr, addrlen): a connectionless
 * AF_UNIX client (glibc syslog(3) to /dev/log, sd_notify to
 * NOTIFY_SOCKET, some DNS helpers) carries the destination path in
 * dest_addr. Untranslated it went to the host fs and the message
 * vanished. Translate dest_addr exactly like connect; everything else
 * (buf/len/flags) passes through. NULL dest_addr → ordinary send. */
static long sendto_native(const tawcroot_syscall_args *args)
{
	const void *dest = (const void *)(uintptr_t)args->e;
	long addrlen = (long)(int)args->f;  /* an int to the kernel */
	if (!dest || addrlen <= 0) {
		return TAWC_RAW(TAWC_SYS_sendto, args->a, args->b, args->c,
				args->d, args->e, args->f);
	}
	struct tawc_sockaddr_un un_out;
	long new_addrlen;
	int close_fd;
	long t = translate_unix_sockaddr(dest, addrlen, &un_out, &new_addrlen,
					 0, 0, &close_fd);
	if (t < 0) return t;
	if (t == 0) {
		return TAWC_RAW(TAWC_SYS_sendto, args->a, args->b, args->c,
				args->d, args->e, args->f);
	}
	long rv = TAWC_RAW(TAWC_SYS_sendto, args->a, args->b, args->c,
			   args->d, (long)&un_out, new_addrlen);
	if (close_fd >= 0) tawc_close(close_fd);
	return rv;
}

static long handle_sendto(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	long hrv;
	if (sock_may_block((int)args->a, args->d) &&
	    sock_handoff_addr(args, uc, 4, (int)args->f > 0 ? args->e : 0,
			      (long)(int)args->f, &hrv))
		return hrv;
	long rv = sendto_native(args);
	if (rv >= 0) return rv;
	struct tawc_rtnl_iov iov = { args->b, args->c };
	return rtnl_send_fallback((int)args->a, rv, &iov, 1);
}

/* Local mirror of struct msghdr (64-bit ABI; matches the kernel's
 * user_msghdr layout). We only touch msg_name / msg_namelen; the iov /
 * control fields are forwarded as the guest gave them. */
struct tawc_msghdr {
	uint64_t msg_name;        /* void*  */
	uint32_t msg_namelen;     /* socklen_t */
	uint32_t _pad;
	uint64_t msg_iov;         /* struct iovec* */
	uint64_t msg_iovlen;
	uint64_t msg_control;
	uint64_t msg_controllen;
	int32_t  msg_flags;
	uint32_t _pad2;
};

/* struct cmsghdr on both 64-bit ABIs: size_t len, int level, int type.
 * Data starts at CMSG_ALIGN(16) = 16. */
struct tawc_cmsghdr {
	uint64_t len;
	int32_t  level;
	int32_t  type;
};
_Static_assert(sizeof(struct tawc_cmsghdr) == 16, "cmsghdr ABI");

/* Largest control buffer scanned for SCM_CREDENTIALS: the creds plus an
 * SCM_RIGHTS of up to 20 fds. Larger buffers forward untouched. */
#define CRED_CONTROL_MAX 128

/* SCM_CREDENTIALS carries the sender's claimed uid/gid, which the kernel
 * only accepts when they are its real ids (or with CAP_SETUID). A guest
 * fills them from getuid()/getgid(), i.e. virtual root, so the send
 * fails with EPERM: GDBus's credential byte broke every GLib D-Bus
 * client (Firefox remoting). Rewrite them to the real ids in a copy of
 * the control buffer; the pid is already real. Returns 1 and fills `buf`
 * when the guest's control data must be replaced by it. A receiver's
 * SCM_CREDENTIALS then shows the real uid; that side is not rewritten
 * (see handle_getsockopt). */
static int fix_scm_credentials(const struct tawc_msghdr *mh,
			       unsigned char buf[CRED_CONTROL_MAX])
{
	uint64_t n = mh->msg_controllen;
	if (!mh->msg_control || n > CRED_CONTROL_MAX ||
	    n < sizeof(struct tawc_cmsghdr) + 12)
		return 0;
	/* A fault here is left for the kernel to report. */
	if (tawc_copy_from_guest(buf, n,
				 (const void *)(uintptr_t)mh->msg_control) != 0)
		return 0;
	/* Real ids, fetched on the first SCM_CREDENTIALS only: SCM_RIGHTS
	 * (every Wayland fd pass) lands here too. */
	uint32_t ids[2] = { 0, 0 };
	int have_ids = 0;
	int changed = 0;
	uint64_t off = 0;
	while (off + sizeof(struct tawc_cmsghdr) <= n) {
		struct tawc_cmsghdr h;
		memcpy(&h, buf + off, sizeof h);
		if (h.len < sizeof h || h.len > n - off) break;
		if (h.level == SOL_SOCKET_LEVEL &&
		    h.type == SCM_CREDENTIALS_TYPE &&
		    h.len >= sizeof h + 12) {
			if (!have_ids) {
				ids[0] = (uint32_t)tawc_getuid();
				ids[1] = (uint32_t)tawc_getgid();
				have_ids = 1;
			}
			/* struct ucred: pid, uid, gid. */
			unsigned char *ug = buf + off + sizeof h + 4;
			if (memcmp(ug, ids, sizeof ids) != 0) {
				memcpy(ug, ids, sizeof ids);
				changed = 1;
			}
		}
		off += (h.len + 7) & ~(uint64_t)7;
	}
	return changed;
}

/* sendmsg(fd, msghdr*, flags): the destination sockaddr lives in
 * msg_name. Copy the msghdr, translate msg_name into a stack-local
 * sockaddr and fix SCM_CREDENTIALS into a stack-local control buffer,
 * repoint, and re-issue. Same connectionless-client failure mode as
 * sendto. */
static long sendmsg_native(const tawcroot_syscall_args *args)
{
	const void *gmsg = (const void *)(uintptr_t)args->b;
	if (!gmsg) {
		return TAWC_RAW(TAWC_SYS_sendmsg, args->a, args->b, args->c,
				0, 0, 0);
	}
	struct tawc_msghdr mh;
	long e = tawc_copy_from_guest(&mh, sizeof mh, gmsg);
	if (e < 0) return TAWC_EFAULT;
	_Alignas(8) unsigned char control[CRED_CONTROL_MAX];
	int creds = fix_scm_credentials(&mh, control);
	struct tawc_sockaddr_un un_out;
	long new_addrlen;
	int close_fd = -1;
	long t = 0;
	if (mh.msg_name != 0 && mh.msg_namelen != 0) {
		t = translate_unix_sockaddr(
			(const void *)(uintptr_t)mh.msg_name,
			(long)(int)mh.msg_namelen,
			&un_out, &new_addrlen, 0, 0, &close_fd);
		if (t < 0) return t;
	}
	if (t == 0 && !creds) {
		return TAWC_RAW(TAWC_SYS_sendmsg, args->a, args->b, args->c,
				0, 0, 0);
	}
	/* Repoint a COPY of the msghdr; the guest's msghdr stays
	 * untouched. */
	if (t == 1) {
		mh.msg_name = (uint64_t)(uintptr_t)&un_out;
		mh.msg_namelen = (uint32_t)new_addrlen;
	}
	if (creds) mh.msg_control = (uint64_t)(uintptr_t)control;
	long rv = TAWC_RAW(TAWC_SYS_sendmsg, args->a, (long)&mh, args->c,
			   0, 0, 0);
	if (close_fd >= 0) tawc_close(close_fd);
	return rv;
}

/* A blocking sendmsg as a handoff; 0 to complete in the handler. The
 * guest's msghdr is copied into the slot's scratch with msg_name
 * pointing at the translated address next to it. */
static int sendmsg_handoff(const tawcroot_syscall_args *args, ucontext_t *uc,
			   long *rv)
{
	long a[6];
	sock_args(args, a);
	struct tawc_msghdr mh;
	if (args->b && tawc_copy_from_guest(&mh, sizeof mh,
					    (const void *)(uintptr_t)args->b))
		return 0;
	struct tawc_handoff h;
	if (tawcroot_handoff_begin(&h) < 0) return 0;
	struct {
		struct tawc_msghdr mh;
		struct tawc_sockaddr_un un;
		_Alignas(8) unsigned char control[CRED_CONTROL_MAX];
	} *sc = h.scratch;
	_Static_assert(sizeof *sc <= TAWCROOT_HANDOFF_SCRATCH_MAX,
		       "sendmsg scratch fits the slot");
	long t = 0, new_len = 0;
	int close_fd = -1;
	if (args->b && mh.msg_name && mh.msg_namelen)
		t = translate_unix_sockaddr(
			(const void *)(uintptr_t)mh.msg_name,
			(long)(int)mh.msg_namelen, &sc->un, &new_len, 0, 1,
			&close_fd);
	if (t < 0 || close_fd >= 0) {
		tawcroot_handoff_cancel(&h);
		if (close_fd >= 0) tawc_close(close_fd);
		if (t >= 0) return 0;
		*rv = t;
		return 1;
	}
	int creds = args->b && fix_scm_credentials(&mh, sc->control);
	size_t len = 0;
	if (t == 1 || creds) {
		sc->mh = mh;
		if (t == 1) {
			sc->mh.msg_name = (uint64_t)(uintptr_t)&sc->un;
			sc->mh.msg_namelen = (uint32_t)new_len;
		}
		if (creds)
			sc->mh.msg_control = (uint64_t)(uintptr_t)sc->control;
		a[1] = (long)(uintptr_t)&sc->mh;
		len = sizeof *sc;
	}
	*rv = tawcroot_handoff_commit(uc, &h, args->nr, a,
				      TAWC_HANDOFF_POST_SOCK, len);
	return 1;
}

static long handle_sendmsg(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	long hrv;
	if (sock_may_block((int)args->a, args->c) &&
	    sendmsg_handoff(args, uc, &hrv))
		return hrv;
	long rv = sendmsg_native(args);
	if (rv >= 0) return rv;
	struct tawc_msghdr mh;
	if (!args->b ||
	    tawc_copy_from_guest(&mh, sizeof mh,
				 (const void *)(uintptr_t)args->b) != 0)
		return rv;
	struct tawc_rtnl_iov iov[16];
	if (mh.msg_iovlen > sizeof iov / sizeof iov[0]) return rv;
	if (mh.msg_iovlen &&
	    tawc_copy_from_guest(iov, mh.msg_iovlen * sizeof iov[0],
				 (const void *)(uintptr_t)mh.msg_iov) != 0)
		return rv;
	return rtnl_send_fallback((int)args->a, rv, iov, mh.msg_iovlen);
}

/* Shared tail for getsockname / getpeername: after the kernel fills
 * (addr, addrlen) with a HOST sockaddr_un, reverse-translate the
 * sun_path back into the guest view so a server re-publishing its bound
 * path advertises a guest-visible path (and we don't leak the host
 * prefix). `nr` is the syscall to issue. guest_addr/guest_lenp are out
 * params; either may be NULL (caller doesn't want the address). */
static long getname_with_reverse(int nr, long a, long guest_addr_l,
				 long guest_lenp_l)
{
	void *guest_addr = (void *)(uintptr_t)guest_addr_l;
	void *guest_lenp = (void *)(uintptr_t)guest_lenp_l;
	if (!guest_addr || !guest_lenp) {
		/* No address requested: forward. */
		return TAWC_RAW(nr, a, guest_addr_l, guest_lenp_l, 0, 0, 0);
	}
	uint32_t guest_cap;
	long e = tawc_copy_from_guest(&guest_cap, sizeof guest_cap, guest_lenp);
	if (e < 0) return TAWC_EFAULT;

	/* Sized as sockaddr_storage (128), not sockaddr_un (110): these
	 * three syscalls serve EVERY address family, and the kernel copies
	 * out of its own `struct sockaddr_storage`, so 128 is the ABI's
	 * hard ceiling and this buffer can never truncate. A bare
	 * sockaddr_un would silently shorten any family needing more than
	 * 110 bytes — none today, but the guest's own buffer is the only
	 * thing that should ever clamp the result. */
	union {
		struct tawc_sockaddr_un un;
		unsigned char           raw[128];
	} kbuf;
	_Static_assert(sizeof kbuf >= sizeof(struct tawc_sockaddr_un),
		       "kernel sockaddr buffer must hold a full sockaddr_un");
	uint32_t klen = sizeof kbuf;
	long rv = TAWC_RAW(nr, a, (long)&kbuf, (long)&klen, 0, 0, 0);
	if (rv < 0) return rv;

	long kern_len = (long)klen;
	/* A uevent stub must look like the netlink socket the guest asked
	 * for, not like the AF_UNIX socket we handed it: libudev's
	 * monitor_set_nl_address() reads nl_pid out of getsockname and
	 * fails the whole monitor if the call errors. Report the address
	 * an autobound netlink socket would have (port id = pid, no
	 * multicast groups). */
	int nl_shape = nr == TAWC_SYS_getsockname &&
		       tawcroot_stub_name_is(0, &kbuf.un, kern_len);
	/* An rtnl stub's peer is rtnl_emu's writer; a netlink socket's
	 * is the kernel, port 0. */
	int nl_peer = nr == TAWC_SYS_getpeername &&
		      tawcroot_stub_fd_is(TAWC_STUB_RTNL, (int)a);
	if (nl_shape || nl_peer) {
		struct tawc_sockaddr_nl nl;
		memset(&nl, 0, sizeof nl);
		nl.nl_family = AF_NETLINK_FAMILY;
		if (nl_shape) nl.nl_pid = tawcroot_rtnl_port_id();
		memcpy(&kbuf, &nl, sizeof nl);
		kern_len = (long)sizeof nl;
	} else {
		reverse_translate_unix_sockaddr(&kbuf.un, &kern_len);
	}

	/* Copy back up to the guest's buffer cap (kernel truncates); write
	 * the FULL translated length to *addrlen regardless (kernel
	 * semantics — the guest learns the real size even when truncated). */
	uint32_t copy = (uint32_t)kern_len;
	if (copy > guest_cap) copy = guest_cap;
	uint32_t report = (uint32_t)kern_len;
	long e2 = 0;
	if ((int32_t)guest_cap < 0)
		e2 = TAWC_EINVAL;
	else if ((copy && tawc_copy_to_guest(guest_addr, &kbuf, copy) < 0) ||
		 tawc_copy_to_guest(guest_lenp, &report, sizeof report) < 0)
		e2 = TAWC_EFAULT;
	return e2 == 0 ? rv : e2;
}

static long handle_getsockname(const tawcroot_syscall_args *args,
			       ucontext_t *uc)
{
	(void)uc;
	return getname_with_reverse(TAWC_SYS_getsockname, args->a,
				    args->b, args->c);
}

static long handle_getpeername(const tawcroot_syscall_args *args,
			       ucontext_t *uc)
{
	(void)uc;
	return getname_with_reverse(TAWC_SYS_getpeername, args->a,
				    args->b, args->c);
}

#if defined(__x86_64__)
/* Legacy `accept` is RET_TRAP'd by Android's untrusted_app filter (it
 * allows only `accept4`), and glibc still issues it for code that
 * predates SOCK_CLOEXEC; gpg-agent busy-loops on ENOSYS. Hand it off
 * as accept4(fd, addr, addrlen, 0), so the wait runs in guest context
 * and answers signals like accept4, which is not trapped at all.
 *
 * The peer address is the kernel's, as for accept4 and recvfrom: a
 * client that bound a pathname shows its host spelling. getpeername
 * still reverse-translates. */
static long handle_accept(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	const long a[6] = { args->a, args->b, args->c, 0, 0, 0 };
	long rv = tawcroot_handoff(uc, TAWC_SYS_accept4, a,
				   TAWC_HANDOFF_POST_NONE, 0, 0);
	/* No slot: a wait may always return early. */
	return rv == TAWC_EAGAIN ? TAWC_EINTR : rv;
}
#endif

/* struct ucred mirror (SO_PEERCRED out-value): pid, uid, gid — three
 * 32-bit words. */
struct tawc_ucred {
	int32_t  pid;
	uint32_t uid;
	uint32_t gid;
};
_Static_assert(sizeof(struct tawc_ucred) == 12, "ucred ABI is 3 words");

/* getsockopt(SOL_SOCKET, SO_PEERCRED) hands back KERNEL credentials,
 * bypassing the virtual identity: server getuid() says 0 but the peer
 * shows the real app uid, so any peer-cred-authenticating server (tmux,
 * dbus-daemon, gpg-agent-style socket auth) rejects every guest client
 * (issue: tmux-so-peercred-real-uid-breaks-peer-cred-check). A peer
 * whose kernel uid is our own real uid IS a guest process, and the
 * guest identity every process starts with is virtual root — so report
 * uid/gid 0 for it, keeping the pid real. A guest that virtually
 * setuid'd away from root still shows 0 (its per-process shadow is
 * unreachable from here) — same bounded stance as the rest of the
 * identity model.
 *
 * Received SCM_CREDENTIALS ancillary data is NOT given the same
 * treatment: that would mean trapping recvmsg, which the header comment
 * above rules out (hottest receive syscall; every Wayland/X11/dbus
 * message). No known workload authenticates that way; revisit if one
 * does. Sent SCM_CREDENTIALS are fixed up (fix_scm_credentials): the
 * kernel refuses a virtual-root claim with EPERM.
 *
 * Everything that isn't SO_PEERCRED forwards verbatim. The rewrite path
 * mirrors getname_with_reverse: issue the syscall into a local buffer,
 * edit, copy back honoring the guest's cap (the kernel clamps
 * SO_PEERCRED to min(optlen, sizeof ucred) and reports the clamped
 * length — issuing with our own clamped local length reproduces that). */
static long handle_getsockopt(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	void *guest_val  = (void *)(uintptr_t)args->d;
	void *guest_lenp = (void *)(uintptr_t)args->e;
	if ((int)args->b != SOL_SOCKET_LEVEL ||
	    (int)args->c != SO_PEERCRED_OPT || !guest_val || !guest_lenp) {
		return TAWC_RAW(TAWC_SYS_getsockopt, args->a, args->b,
				args->c, args->d, args->e, 0);
	}

	uint32_t guest_cap;
	long e = tawc_copy_from_guest(&guest_cap, sizeof guest_cap, guest_lenp);
	if (e < 0) return TAWC_EFAULT;
	if ((int32_t)guest_cap < 0) return TAWC_EINVAL;  /* kernel order */

	struct tawc_ucred cred = { 0 };
	uint32_t klen = guest_cap < sizeof cred ? guest_cap
					        : (uint32_t)sizeof cred;
	long rv = TAWC_RAW(TAWC_SYS_getsockopt, args->a, args->b, args->c,
			   (long)&cred, (long)&klen, 0);
	if (rv < 0) return rv;

	uint32_t real_uid = (uint32_t)tawc_getuid();
	if (klen >= 8 && cred.uid == real_uid) {
		cred.uid = 0;
		if (klen >= sizeof cred) cred.gid = 0;
	}

	if (klen > 0) {
		long ce = tawc_copy_to_guest(guest_val, &cred, klen);
		if (ce < 0) return TAWC_EFAULT;
	}
	long le = tawc_copy_to_guest(guest_lenp, &klen, sizeof klen);
	if (le < 0) return TAWC_EFAULT;
	return rv;
}

/* socket(AF_NETLINK, *, NETLINK_AUDIT) is denied by Android's SELinux
 * app policy with EACCES. libaudit consumers (Debian libpam, sshd built
 * with --with-linux-audit) only tolerate EINVAL/EPROTONOSUPPORT/
 * EAFNOSUPPORT from audit_open() — "kernel without CONFIG_AUDIT" — and
 * treat every other errno as a hard failure: pam_acct_mgmt returns
 * PAM_SYSTEM_ERR (breaking su/login/sshd rootfs-wide) and sshd fatals
 * on TTY logins from linux_audit_write_entry. Answer EPROTONOSUPPORT —
 * the exact errno netlink_create() gives for a protocol left
 * unregistered by an audit-less kernel — so the guest sees that
 * kernel. Everything else passes through. */
static long handle_socket(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	if ((int)args->a == AF_NETLINK_FAMILY &&
	    (int)args->c == NETLINK_AUDIT_PROTO)
		return TAWC_EPROTONOSUPPORT;
	/* NETLINK_ROUTE sockets are created fine, but are useless where
	 * the kernel denies bind and RTM_GETLINK — see rtnl_emu.c. */
	long base = (long)args->b & SOCK_TYPE_MASK;
	if ((int)args->a == AF_NETLINK_FAMILY &&
	    (int)args->c == NETLINK_ROUTE_PROTO &&
	    (base == SOCK_RAW_TYPE || base == SOCK_DGRAM_TYPE) &&
	    tawcroot_rtnl_denied()) {
		long stub = tawcroot_stub_open(TAWC_STUB_RTNL, (long)args->b);
		if (stub >= 0) return stub;
	}
	long rv = TAWC_RAW(TAWC_SYS_socket, args->a, args->b, args->c,
			   0, 0, 0);
	/* Substitute a silent stub only for the uevent monitor, and only
	 * once the kernel has actually refused us (see above). */
	if ((rv == TAWC_EACCES || rv == TAWC_EPERM) &&
	    (int)args->a == AF_NETLINK_FAMILY &&
	    (int)args->c == NETLINK_KOBJECT_UEVENT_PROTO) {
		long stub = tawcroot_stub_open(TAWC_STUB_UEVENT, (long)args->b);
		if (stub >= 0) return stub;
	}
	return rv;
}

void tawcroot_socket_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_socket,      handle_socket);
	tawcroot_dispatch_install(TAWC_SYS_bind,        handle_bind);
	tawcroot_dispatch_install(TAWC_SYS_connect,     handle_connect);
#if defined(__x86_64__)
	tawcroot_dispatch_install(TAWC_SYS_accept,      handle_accept);
#endif
	tawcroot_handoff_register_post(TAWC_HANDOFF_POST_SOCK, sock_post);
	tawcroot_dispatch_install(TAWC_SYS_sendto,      handle_sendto);
	tawcroot_dispatch_install(TAWC_SYS_sendmsg,     handle_sendmsg);
	tawcroot_dispatch_install(TAWC_SYS_getsockname, handle_getsockname);
	tawcroot_dispatch_install(TAWC_SYS_getpeername, handle_getpeername);
	tawcroot_dispatch_install(TAWC_SYS_getsockopt,  handle_getsockopt);
	/* Only SO_PEERCRED is rewritten. Other levels' option 17 trap too
	 * and are forwarded. */
	tawcroot_dispatch_trap_if(TAWC_SYS_getsockopt, TAWC_TRAP_ARG_EQ, 2,
				  SO_PEERCRED_OPT);
}
