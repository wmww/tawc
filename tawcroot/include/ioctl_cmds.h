/* The ioctl commands handle_ioctl (syscalls_ioctl.c) does more than
 * forward: the termios2 family and the netdevice gets. The filter traps
 * ioctl only for these (low 32 bits, the kernel's unsigned int cmd);
 * every other ioctl runs natively. hosted test_ioctl_trap checks that
 * the handler forwards every other cmd untouched. */

#pragma once

#define TAWC_IOCTL_TRAPPED_CMDS                                         \
	0x802C542AU, /* TCGETS2 */                                      \
	0x402C542BU, /* TCSETS2 */                                      \
	0x402C542CU, /* TCSETSW2 */                                     \
	0x402C542DU, /* TCSETSF2 */                                     \
	0x8910U,     /* SIOCGIFNAME */                                  \
	0x8912U,     /* SIOCGIFCONF */                                  \
	0x8913U,     /* SIOCGIFFLAGS */                                 \
	0x891dU,     /* SIOCGIFMETRIC */                                \
	0x8921U,     /* SIOCGIFMTU */                                   \
	0x8933U,     /* SIOCGIFINDEX */                                 \
	0x8942U      /* SIOCGIFTXQLEN */
