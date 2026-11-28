/* The filter traps ioctl only for TAWC_IOCTL_TRAPPED_CMDS (ioctl_cmds.h).
 * That is only sound while handle_ioctl forwards every other command
 * untouched: one raw ioctl with the guest's six arguments, its result
 * returned as is, even on EACCES (where the listed commands fall back).
 * Checked here over the tty and socket ioctl ranges, their _IOC
 * encodings and the listed commands' neighbours. */

#include <cleat/test.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include "hosted.h"
#include "raw_syscall_host.h"

#include "ioctl_cmds.h"
#include "sysnr.h"

static int  g_same, g_other;
static long g_want[6];

/* The guest's ioctl, and anything a fallback would do instead (another
 * ioctl, a socket, a guest-memory copy), all fail EACCES. (A rescue
 * re-run repeats the guest's ioctl; that is still forwarding.) */
static bool count_hook(long nr, const long args[6], long *ret)
{
	if (nr == TAWC_SYS_ioctl && memcmp(args, g_want, sizeof g_want) == 0)
		g_same++;
	else if (nr == TAWC_SYS_ioctl || nr == TAWC_SYS_socket ||
		 nr == TAWC_SYS_process_vm_readv ||
		 nr == TAWC_SYS_process_vm_writev)
		g_other++;
	else
		return false;
	*ret = -EACCES;
	return true;
}

test(hosted_ioctl_unlisted_cmds_pass_through)
{
	th_view v;
	th_setup(&v, "ioctl-trap");
	static const uint32_t listed[] = { TAWC_IOCTL_TRAPPED_CMDS };
	size_t nl = sizeof listed / sizeof listed[0];

	static uint32_t cmds[4 * 256 + 0x200 + 64];
	size_t n = 0;
	for (uint32_t c = 0x5400; c < 0x5500; c++) cmds[n++] = c;
	for (uint32_t c = 0x8900; c < 0x8a00; c++) cmds[n++] = c;
	/* _IOR/_IOW/_IOWR('T', nr, 44 bytes): the termios2 encodings. */
	for (uint32_t nr = 0; nr < 256; nr++) {
		cmds[n++] = 0x802C5400U | nr;
		cmds[n++] = 0x402C5400U | nr;
		cmds[n++] = 0xC02C5400U | nr;
	}
	for (size_t k = 0; k < nl; k++) {
		cmds[n++] = listed[k] - 1;
		cmds[n++] = listed[k] + 1;
	}

	long passed = 0;
	int fell_back[sizeof listed / sizeof listed[0]] = { 0 };
	for (size_t i = 0; i < n; i++) {
		int is_listed = -1;
		for (size_t k = 0; k < nl; k++)
			if (listed[k] == cmds[i]) is_listed = (int)k;
		long a[6] = { 5, (long)((1UL << 32) | cmds[i]), 0x1234, 7, 8, 9 };
		memcpy(g_want, a, sizeof a);
		g_same = g_other = 0;
		tawcroot_test_raw_hook = count_hook;
		long r = th_sys(TAWC_SYS_ioctl, a[0], a[1], a[2], a[3], a[4],
				a[5]);
		tawcroot_test_raw_hook = NULL;
		if (is_listed >= 0) {
			fell_back[is_listed] |= g_other > 0;
			continue;
		}
		test_int_eq(r, -EACCES);
		test_int_eq(g_other, 0);
		test_true(g_same >= 1);
		passed++;
	}
	test_true(passed > 1000);
	/* Each listed command really does more than forward, or it has no
	 * business being trapped. */
	for (size_t k = 0; k < nl; k++) test_true(fell_back[k]);
	th_teardown(&v);
}
