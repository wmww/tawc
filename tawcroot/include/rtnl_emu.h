/* NETLINK_ROUTE emulation for kernels that deny it to the app uid.
 * See rtnl_emu.c.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* One guest iovec: `base` is a GUEST pointer. */
struct tawc_rtnl_iov {
	uint64_t base;
	uint64_t len;
};

/* Stub sockets: an AF_UNIX datagram socket standing in for a netlink
 * socket the kernel denies, bound to the abstract name
 * "\0<tag><pid>.<seq>" so later syscalls recognize it with no fd
 * bookkeeping: nothing to keep in sync across fork/exec, nothing to
 * confuse when the guest closes the fd and the number is reused. */
#define TAWC_STUB_RTNL   "tawcroot-rtnl."
#define TAWC_STUB_UEVENT "tawcroot-uevent."

/* A new stub; `type` is the guest's socket type word, whose base type
 * becomes SOCK_DGRAM (AF_UNIX has no raw sockets) and whose
 * SOCK_CLOEXEC / SOCK_NONBLOCK are kept. Returns the fd or -errno. */
long tawcroot_stub_open(const char *tag, long type);

/* The kernel-reported sockaddr `addr` (`len` bytes) names a stub with
 * `tag`; NULL matches either. */
int tawcroot_stub_name_is(const char *tag, const void *addr, long len);

/* `fd` is a stub with `tag` (one getsockname). */
int tawcroot_stub_fd_is(const char *tag, int fd);

/* True iff this process's kernel denies NETLINK_ROUTE bind (Android
 * app domain), probed once. */
int tawcroot_rtnl_denied(void);

/* Forget the probe result and close the writer. Test teardown only. */
void tawcroot_rtnl_reset(void);

/* Handle the datagram the guest sent on stub `fd`, gathered from
 * `iov`. Queues the replies on the stub and returns the byte count, or
 * -errno. */
long tawcroot_rtnl_send(int fd, const struct tawc_rtnl_iov *iov,
			size_t n_iov);

/* The port id getsockname reports for a stub (and replies carry). */
unsigned int tawcroot_rtnl_port_id(void);
