/* ioctl: the termios2 and netdevice fallbacks for Android's ioctl
 * allowlist. Everything else passes through. */

#include <stddef.h>
#include <stdint.h>

#include "dispatch.h"
#include "errno_neg.h"
#include "fdtab.h"
#include "io.h"
#include "raw_sys.h"
#include "sysnr.h"
#include "tawc_uapi.h"
#include "usercopy.h"

/* termios2 ioctls: Android's tty xperm allowlist covers TCGETS/TCSETS*
 * but on some policies (the Android 15 emulator) not the termios2
 * family, which SELinux refuses with EACCES. glibc's tcgetattr only
 * falls back on EINVAL, so bash decides stdin is no tty (no prompt).
 * The native ioctl goes first (other devices allow it); only EACCES
 * falls back to the legacy one. The first 36 bytes are shared; termios2
 * adds c_ispeed/c_ospeed, zeroed on get and dropped on set — CBAUD in
 * c_cflag still carries the speed. */
/* asm-generic/ioctl.h numbers (same layout for x86_64 and aarch64). */
#define TAWC_TCGETS    0x5401U
#define TAWC_TCSETS    0x5402U
#define TAWC_TCSETSW   0x5403U
#define TAWC_TCSETSF   0x5404U
#define TAWC_TCGETS2   0x802C542AU  /* _IOR('T', 0x2A, struct termios2) */
#define TAWC_TCSETS2   0x402C542BU  /* _IOW('T', 0x2B, struct termios2) */
#define TAWC_TCSETSW2  0x402C542CU  /* _IOW('T', 0x2C, struct termios2) */
#define TAWC_TCSETSF2  0x402C542DU  /* _IOW('T', 0x2D, struct termios2) */

#define TAWC_KERN_TERMIOS_SIZE   36  /* asm/termbits.h: 4*4 + 1 + 19 */
#define TAWC_KERN_TERMIOS2_TAIL   8  /* speed_t c_ispeed + speed_t c_ospeed */

static long handle_tcgets2_fallback(long fd, long arg)
{
	unsigned char buf[TAWC_KERN_TERMIOS_SIZE + TAWC_KERN_TERMIOS2_TAIL] =
		{0};
	long rv = TAWC_RAW(TAWC_SYS_ioctl, fd,
	                   (long)TAWC_TCGETS, (long)buf, 0, 0, 0);
	if (rv < 0) return rv;
	long e = tawc_copy_to_guest((void *)(uintptr_t)arg, buf, sizeof buf);
	return e < 0 ? TAWC_EFAULT : rv;
}

static long handle_tcsets2_fallback(long fd, unsigned int cmd, long arg)
{
	unsigned char buf[TAWC_KERN_TERMIOS_SIZE];
	long e = tawc_copy_from_guest(buf, sizeof buf,
	                              (const void *)(uintptr_t)arg);
	if (e < 0) return TAWC_EFAULT;
	unsigned int legacy =
		(cmd == TAWC_TCSETS2)  ? TAWC_TCSETS  :
		(cmd == TAWC_TCSETSW2) ? TAWC_TCSETSW : TAWC_TCSETSF;
	return TAWC_RAW(TAWC_SYS_ioctl, fd,
	                (long)legacy, (long)buf, 0, 0, 0);
}

/* Read-only netdevice ioctls answer the same on any socket family, but
 * Android allows them only on inet sockets; glibc's if_indextoname uses
 * AF_UNIX (libtorrent then skips every tracker). On EACCES, retry on a
 * transient AF_INET socket. */
static int is_netdev_get_ioctl(unsigned int cmd)
{
	switch (cmd) {
	case 0x8910:  /* SIOCGIFNAME */
	case 0x8912:  /* SIOCGIFCONF */
	case 0x8913:  /* SIOCGIFFLAGS */
	case 0x891d:  /* SIOCGIFMETRIC */
	case 0x8921:  /* SIOCGIFMTU */
	case 0x8933:  /* SIOCGIFINDEX */
	case 0x8942:  /* SIOCGIFTXQLEN */
		return 1;
	}
	return 0;
}

static long netdev_ioctl_on_inet(unsigned int cmd, long arg)
{
	long s = TAWC_RAW(TAWC_SYS_socket, 2 /* AF_INET */,
			  2 /* SOCK_DGRAM */ | O_CLOEXEC, 0, 0, 0, 0);
	if (s < 0) return TAWC_EACCES;
	long rv = TAWC_RAW(TAWC_SYS_ioctl, s, (long)cmd, arg, 0, 0, 0);
	tawc_close((int)s);
	return rv;
}

static long handle_ioctl(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	long fd  = args->a;
	unsigned int cmd = (unsigned int)args->b;
	long arg = args->c;

	if (cmd == TAWC_TCGETS2 || cmd == TAWC_TCSETS2 ||
	    cmd == TAWC_TCSETSW2 || cmd == TAWC_TCSETSF2) {
		long rv = TAWC_RAW(TAWC_SYS_ioctl, fd, (long)cmd, arg,
		                   args->d, args->e, args->f);
		if (rv != TAWC_EACCES) return rv;
		if (cmd == TAWC_TCGETS2)
			return handle_tcgets2_fallback(fd, arg);
		return handle_tcsets2_fallback(fd, cmd, arg);
	}
	long rv = TAWC_RAW(TAWC_SYS_ioctl, fd, args->b, arg,
	                   args->d, args->e, args->f);
	if (rv == TAWC_EACCES && is_netdev_get_ioctl(cmd))
		return netdev_ioctl_on_inet(cmd, arg);
	return rv;
}

void tawcroot_ioctl_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_ioctl, handle_ioctl);
}
