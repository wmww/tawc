/* The ioctl commands handle_ioctl (syscalls_ioctl.c) does more than
 * forward: the termios2 family and the netdevice gets. One table: the
 * handler looks cmds up in it and registers one filter predicate per
 * entry, so the filter traps ioctl only for these (low 32 bits, the
 * kernel's unsigned int cmd) and every other ioctl runs natively.
 * hosted test_ioctl_trap checks the handler forwards every other cmd
 * untouched.
 *
 * X(cmd, kind, legacy): kind is TERMIOS2_GET/_SET (EACCES falls back to
 * the legacy termios cmd) or NETDEV_GET (EACCES retries on an AF_INET
 * socket; legacy unused). asm-generic/ioctl.h numbers, same on x86_64
 * and aarch64. */

#pragma once

#define TAWC_IOCTL_TRAPPED(X)                                           \
	X(0x802C542AU, TERMIOS2_GET, 0x5401U) /* TCGETS2  -> TCGETS */  \
	X(0x402C542BU, TERMIOS2_SET, 0x5402U) /* TCSETS2  -> TCSETS */  \
	X(0x402C542CU, TERMIOS2_SET, 0x5403U) /* TCSETSW2 -> TCSETSW */ \
	X(0x402C542DU, TERMIOS2_SET, 0x5404U) /* TCSETSF2 -> TCSETSF */ \
	X(0x8910U,     NETDEV_GET,   0)       /* SIOCGIFNAME */         \
	X(0x8912U,     NETDEV_GET,   0)       /* SIOCGIFCONF */         \
	X(0x8913U,     NETDEV_GET,   0)       /* SIOCGIFFLAGS */        \
	X(0x891dU,     NETDEV_GET,   0)       /* SIOCGIFMETRIC */       \
	X(0x8921U,     NETDEV_GET,   0)       /* SIOCGIFMTU */          \
	X(0x8933U,     NETDEV_GET,   0)       /* SIOCGIFINDEX */        \
	X(0x8942U,     NETDEV_GET,   0)       /* SIOCGIFTXQLEN */

/* The bare cmd list, for array initialisers: { TAWC_IOCTL_TRAPPED_CMDS }. */
#define TAWC_IOCTL_CMD_ONLY_(cmd, kind, legacy) cmd,
#define TAWC_IOCTL_TRAPPED_CMDS TAWC_IOCTL_TRAPPED(TAWC_IOCTL_CMD_ONLY_)
